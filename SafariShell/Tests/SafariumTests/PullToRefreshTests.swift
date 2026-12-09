import XCTest
import AppKit
import QuartzCore
@testable import Safarium

/// Tests for the macOS 27.3 Safari-matched vector `PullToRefreshView` and `NativePullToRefreshController`
/// covering all 7 pull-to-refresh gestures, exact two-zone rubber-band kinematics, and recoil/spin curves.
@MainActor
final class PullToRefreshTests: HermeticTestCase {

    override func setUp() {
        super.setUp()
        _ = NSApplication.shared
    }

    private func makeView(width: CGFloat = 100, height: CGFloat = 52) -> PullToRefreshView {
        let view = PullToRefreshView(frame: NSRect(x: 0, y: 0, width: width, height: height))
        view.layout()
        return view
    }

    private func makeHarness() -> (NativePullToRefreshController, NSView, NSView, PullToRefreshView) {
        let stage = NSView(frame: NSRect(x: 0, y: 0, width: 1200, height: 900))
        stage.wantsLayer = true
        let target = NSView(frame: stage.bounds)
        target.wantsLayer = true
        let spinner = PullToRefreshView(frame: stage.bounds)
        stage.addSubview(target)
        stage.addSubview(spinner)
        spinner.layout()
        let ctrl = NativePullToRefreshController()
        ctrl.attach(targetView: target, stageView: stage, spinnerView: spinner)
        return (ctrl, stage, target, spinner)
    }

    private func gapLayer(_ view: PullToRefreshView) -> CALayer {
        view.layer?.sublayers?.first ?? CALayer()
    }

    private func hostLayer(_ view: PullToRefreshView) -> CALayer {
        guard let host = view.layer?.sublayers?.first?.sublayers?.first else {
            XCTFail("spinner host layer missing")
            return CALayer()
        }
        return host
    }

    private func spokeLayers(_ view: PullToRefreshView) -> [CALayer] {
        hostLayer(view).sublayers ?? []
    }

    // MARK: DisplayState model

    func testDisplayStateEquality() {
        XCTAssertEqual(PullToRefreshView.DisplayState.hidden, .hidden)
        XCTAssertEqual(PullToRefreshView.DisplayState.pulling(progress: 0.5, opacity: 1),
                       .pulling(progress: 0.5, opacity: 1))
        XCTAssertNotEqual(PullToRefreshView.DisplayState.pulling(progress: 0.5, opacity: 1),
                          .pulling(progress: 0.6, opacity: 1))
        XCTAssertNotEqual(PullToRefreshView.DisplayState.pulling(progress: 0.5, opacity: 1),
                          .pulling(progress: 0.5, opacity: 0.9))
        XCTAssertEqual(PullToRefreshView.DisplayState.spinning(popScale: 1, opacity: 1),
                       .spinning(popScale: 1, opacity: 1, shiftUp: 0, rotationRadians: 0))
        XCTAssertNotEqual(PullToRefreshView.DisplayState.spinning(popScale: 1, opacity: 1),
                          .spinning(popScale: 1, opacity: 1, shiftUp: 3))
        XCTAssertNotEqual(PullToRefreshView.DisplayState.spinning(popScale: 1, opacity: 1),
                          .spinning(popScale: 1, opacity: 1, rotationRadians: 0.5))
        XCTAssertNotEqual(PullToRefreshView.DisplayState.hidden, .pulling(progress: 0, opacity: 0))
        XCTAssertNotEqual(PullToRefreshView.DisplayState.pulling(progress: 1, opacity: 1),
                          .spinning(popScale: 1, opacity: 1))
    }

    // MARK: Geometry & Vector Spoke Contract

    func testSpinnerGeometryMatchesSafari273() {
        XCTAssertEqual(PullToRefreshView.spokeCount, 8)
        XCTAssertEqual(PullToRefreshView.spinnerSize, 23.2, accuracy: 1e-6)
        XCTAssertEqual(PullToRefreshView.centerOffsetBelowToolbar, 31.5, accuracy: 1e-6)

        let view = makeView()
        let host = hostLayer(view)
        XCTAssertEqual(host.bounds.size.width, 23.2, accuracy: 1e-6)
        XCTAssertEqual(host.bounds.size.height, 23.2, accuracy: 1e-6)
        XCTAssertTrue(host.isHidden)
        XCTAssertEqual(host.opacity, 0)
        XCTAssertEqual(spokeLayers(view).count, 8)
    }

    func testRevealGapCoversInsetPlusPullAndPinsSpinnerCenter() {
        let view = makeView(width: 100, height: 400)
        view.contentTopInset = 52
        XCTAssertTrue(gapLayer(view).isHidden)

        let scale = max(1.0, view.window?.backingScaleFactor ?? NSScreen.main?.backingScaleFactor ?? 2.0)
        let snap: (CGFloat) -> CGFloat = { ($0 * scale).rounded() / scale }

        view.setReveal(64, fill: .white)
        let gap = gapLayer(view)
        XCTAssertFalse(gap.isHidden)
        XCTAssertEqual(gap.frame.minY, 400 - 116, accuracy: 1e-6)
        XCTAssertEqual(gap.frame.height, 116, accuracy: 1e-6)
        XCTAssertEqual(hostLayer(view).position.x, snap(50), accuracy: 1e-6)
        XCTAssertEqual(hostLayer(view).position.y, snap(116 - (52 + 31.5)), accuracy: 1e-6)

        // Pulling further to 180 pt keeps spinner fixed at 31.5 pt below toolbar.
        view.setReveal(180, fill: .white)
        let deepGap = gapLayer(view)
        XCTAssertEqual(deepGap.frame.height, 232, accuracy: 1e-6)
        XCTAssertEqual(hostLayer(view).position.y, snap(232 - (52 + 31.5)), accuracy: 1e-6)

        view.setReveal(-20, fill: .white)
        XCTAssertTrue(gapLayer(view).isHidden)
    }

    func testHitTestNeverCapturesPointer() {
        let view = makeView()
        XCTAssertNil(view.hitTest(NSPoint(x: 10, y: 10)))
    }

    func testPullSpokeAlphaFollowsExactSafariLaw() {
        // At off = 92 / 104 (p = 0.8846), all 8 spokes step linearly by p * (1 - p).
        let p: CGFloat = 91.5 / 104.0
        let view = makeView()
        view.render(state: .pulling(progress: p, opacity: p))
        let ops = view.spokeOpacitiesForTesting
        XCTAssertEqual(ops.count, 8)
        for s in 0..<8 {
            let expectedRel = max(0.0, 1.0 - CGFloat(s) * (1.0 - p))
            XCTAssertEqual(CGFloat(ops[s]), expectedRel, accuracy: 1e-4)
        }
        // Effective alpha at s=0 is p, at s=7 is p * max(0, 1 - 7*(1-p)) ~= 0.14.
        XCTAssertEqual(PullToRefreshView.spokeEffectiveAlpha(index: 0, progress: p), p, accuracy: 1e-4)
        XCTAssertEqual(PullToRefreshView.spokeEffectiveAlpha(index: 7, progress: 68.0 / 104.0), 0.0, accuracy: 1e-4)
    }

    func testRenderHiddenAndSpinningTransforms() {
        let view = makeView()
        view.render(state: .pulling(progress: 0.5, opacity: 0.6))
        XCTAssertFalse(hostLayer(view).isHidden)
        XCTAssertEqual(hostLayer(view).opacity, 0.6, accuracy: 1e-6)

        view.render(state: .pulling(progress: 0.5, opacity: 0.004))
        XCTAssertTrue(hostLayer(view).isHidden)

        view.render(state: .spinning(popScale: 1.22, opacity: 1.0, shiftUp: 10, rotationRadians: 0))
        let t = hostLayer(view).transform
        XCTAssertEqual(t.m42, 10, accuracy: 1e-6)
        XCTAssertEqual(t.m11, 1.22, accuracy: 1e-6)
        XCTAssertEqual(t.m22, 1.22, accuracy: 1e-6)
        XCTAssertTrue(view.spokeOpacitiesForTesting.allSatisfy { abs($0 - 1.0) < 1e-5 })

        // Clockwise 90-deg rotation in non-flipped (+Y up) coordinates -> -pi/2 around Z.
        view.render(state: .spinning(popScale: 1.0, opacity: 1.0, shiftUp: 0, rotationRadians: .pi * 0.5))
        let r = hostLayer(view).transform
        XCTAssertEqual(r.m11, 0.0, accuracy: 1e-5)
        XCTAssertEqual(r.m12, -1.0, accuracy: 1e-5)

        view.render(state: .hidden)
        XCTAssertTrue(hostLayer(view).isHidden)
        XCTAssertTrue(CATransform3DIsIdentity(hostLayer(view).transform))
    }

    func testLightAndDarkInkMatchSafari273() throws {
        let view = makeView()
        view.apply(theme: AdaptiveChromeTheme(sampledColor: .black, relativeLuminance: 0, prefersLightInk: true))
        let darkBg = try XCTUnwrap(spokeLayers(view).first?.backgroundColor)
        let dc = try XCTUnwrap(NSColor(cgColor: darkBg)?.usingColorSpace(.sRGB))
        XCTAssertEqual(dc.redComponent, 1.0, accuracy: 0.005)
        XCTAssertEqual(dc.alphaComponent, 0.55, accuracy: 0.005)

        view.apply(theme: AdaptiveChromeTheme(sampledColor: .white, relativeLuminance: 1, prefersLightInk: false))
        let lightBg = try XCTUnwrap(spokeLayers(view).first?.backgroundColor)
        let lc = try XCTUnwrap(NSColor(cgColor: lightBg)?.usingColorSpace(.sRGB))
        XCTAssertEqual(lc.redComponent, 0.0, accuracy: 0.005)
        XCTAssertEqual(lc.alphaComponent, 0.50, accuracy: 0.005)
    }

    // MARK: Exact Safari 27.3 Single-Event Rubber-Band & Physics

    func testTwoZoneRubberBandIsSmoothAndFrameRateIndependent() {
        let H: CGFloat = 848
        var off: CGFloat = 0
        for _ in 0..<32 {
            off = NativePullToRefreshController.applyPullDelta(current: off, deltaY: 2, viewportHeight: H).offset
        }
        XCTAssertEqual(off, 64.0, accuracy: 1e-6)

        // Small 120 Hz events (100 x +2 pt = 200 pt) must match a single +200 pt drag (no per-event ceil ratcheting!).
        var fineOff = off
        for _ in 0..<100 {
            fineOff = NativePullToRefreshController.applyPullDelta(current: fineOff, deltaY: 2, viewportHeight: H).offset
        }
        let coarseOff = NativePullToRefreshController.applyPullDelta(current: off, deltaY: 200, viewportHeight: H).offset
        XCTAssertEqual(fineOff, coarseOff, accuracy: 1e-4)
        let expectedExcess = (0.14 * 200.0 * H) / (H + 0.14 * 200.0)
        XCTAssertEqual(fineOff, 64.0 + expectedExcess, accuracy: 1e-4)

        // Dragging back up is always 1:1 un-damped across and below 64 pt.
        let backAbove = NativePullToRefreshController.applyPullDelta(current: 80, deltaY: -10, viewportHeight: H)
        XCTAssertEqual(backAbove.offset, 70, accuracy: 1e-6)
        let backBelow = NativePullToRefreshController.applyPullDelta(current: 70, deltaY: -20, viewportHeight: H)
        XCTAssertEqual(backBelow.offset, 50, accuracy: 1e-6)
        let backZero = NativePullToRefreshController.applyPullDelta(current: 10, deltaY: -25, viewportHeight: H)
        XCTAssertEqual(backZero.offset, 0, accuracy: 1e-6)
        XCTAssertEqual(backZero.residualDownScrollDY, -15, accuracy: 1e-6)
    }

    func testPopScaleAndCriticallyDampedSpinCurves() {
        XCTAssertEqual(NativePullToRefreshController.popScale(for: 0), 1.0, accuracy: 1e-4)
        XCTAssertEqual(NativePullToRefreshController.popScale(for: 0.068), 1.22, accuracy: 1e-4)
        XCTAssertEqual(NativePullToRefreshController.popScale(for: 0.200), 1.0, accuracy: 1e-4)
        XCTAssertEqual(NativePullToRefreshController.popScale(for: 0.500), 1.0, accuracy: 1e-4)

        // Measured Safari g6 angle at t = 0.549s -> ~62 deg, t = 2.625s -> ~176 deg.
        let degHalf = NativePullToRefreshController.spinAngleRadians(for: 0.549) * 180.0 / .pi
        let degEnd = NativePullToRefreshController.spinAngleRadians(for: 2.625) * 180.0 / .pi
        XCTAssertEqual(degHalf, 62.0, accuracy: 1.5)
        XCTAssertEqual(degEnd, 176.0, accuracy: 1.0)
    }

    // MARK: All 7 Pull-to-Refresh Gestures

    private func send(
        _ ctrl: NativePullToRefreshController,
        dy: CGFloat,
        dx: CGFloat = 0,
        phase: NSEvent.Phase,
        mom: NSEvent.Phase = [],
        atTop: Bool = true,
        now: CFTimeInterval
    ) -> NativePullToRefreshController.ScrollAction {
        ctrl.handleScrollDelta(
            deltaX: dx,
            deltaY: dy,
            hasPreciseDeltas: true,
            phase: phase,
            momentumPhase: mom,
            atTop: atTop,
            isReloadableWebPage: true,
            topInset: 52,
            viewportHeight: 848,
            pageBackground: .white,
            now: now
        )
    }

    func testHalfPullHoldAndFullReleaseUnwindsDuringRecoil() {
        let (ctrl, _, _, spinner) = makeHarness()
        var reloads = 0
        ctrl.onTriggerRefresh = { reloads += 1 }

        XCTAssertEqual(send(ctrl, dy: 0, phase: .mayBegin, now: 0.0), .passThrough)
        XCTAssertEqual(send(ctrl, dy: 40, phase: .began, now: 0.01), .cancelChromiumGesture)
        XCTAssertEqual(send(ctrl, dy: 24, phase: .changed, now: 0.02), .consume)
        for i in 0..<20 {
            _ = send(ctrl, dy: 7, phase: .changed, now: 0.03 + Double(i) * 0.01)
        }
        let peak = ctrl.overscrollOffset
        XCTAssertGreaterThan(peak, 80.0)
        XCTAssertLessThan(peak, 104.0)
        XCTAssertEqual(reloads, 0)
        XCTAssertEqual(ctrl.phaseNameForTesting, "pulling")

        // Release fingers: MUST recoil via exp(-12.5*t) while keeping spinner visible & unwinding!
        XCTAssertEqual(send(ctrl, dy: 0, phase: .ended, now: 0.50), .consume)
        XCTAssertEqual(ctrl.phaseNameForTesting, "recoiling")
        ctrl.stepForTesting(at: 0.58) // 80ms -> e^-1 ~= 0.3679
        XCTAssertEqual(ctrl.overscrollOffset, peak * CGFloat(exp(-1.0)), accuracy: 0.2)
        if case .pulling(let p, let op) = spinner.lastState {
            XCTAssertEqual(p, ctrl.overscrollOffset / 104.0, accuracy: 1e-3)
            XCTAssertEqual(op, p, accuracy: 1e-3)
        } else {
            XCTFail("Spinner must remain in .pulling unwinding state during half-pull recoil, got \(spinner.lastState)")
        }

        ctrl.stepForTesting(at: 1.10)
        XCTAssertEqual(ctrl.overscrollOffset, 0.0, accuracy: 1e-4)
        XCTAssertEqual(ctrl.phaseNameForTesting, "idle")
        XCTAssertEqual(spinner.lastState, .hidden)
    }

    func testHalfPullSlowReleaseIsSymmetricAndHandsOffResidual() {
        let (ctrl, _, _, spinner) = makeHarness()
        _ = send(ctrl, dy: 64, phase: .began, now: 0.0)
        _ = send(ctrl, dy: 120, phase: .changed, now: 0.05)
        let peak = ctrl.overscrollOffset
        XCTAssertGreaterThan(peak, 78.0)
        let stateAtPeakUp = spinner.lastState

        // Drag slowly back up 1:1 past 64 pt, then re-pull the same amount.
        _ = send(ctrl, dy: -(peak - 64.0), phase: .changed, now: 0.25)
        XCTAssertEqual(ctrl.overscrollOffset, 64.0, accuracy: 1e-4)
        _ = send(ctrl, dy: -24, phase: .changed, now: 0.30)
        XCTAssertEqual(ctrl.overscrollOffset, 40.0, accuracy: 1e-4)
        _ = send(ctrl, dy: 24, phase: .changed, now: 0.35)
        _ = send(ctrl, dy: 120, phase: .changed, now: 0.40)
        XCTAssertEqual(spinner.lastState, stateAtPeakUp, "zero hysteresis between pull up and drag down")

        // Dragging past 0 hands residual downward delta directly to Chromium.
        let handoff = send(ctrl, dy: -(peak + 15.0), phase: .changed, now: 0.60)
        XCTAssertEqual(handoff, .forwardResidual(deltaY: -15, synthesizeBegan: true))
        XCTAssertEqual(ctrl.overscrollOffset, 0.0, accuracy: 1e-4)
    }

    func testFullPullTriggersImmediatelyWhileHeldAndDismissesWhileStillHeld() {
        let (ctrl, _, _, spinner) = makeHarness()
        var reloads = 0
        ctrl.onTriggerRefresh = { reloads += 1 }

        _ = send(ctrl, dy: 64, phase: .began, now: 0.0)
        _ = send(ctrl, dy: 280, phase: .changed, now: 0.20)
        XCTAssertLessThan(ctrl.overscrollOffset, 104.0)
        XCTAssertGreaterThan(ctrl.overscrollOffset, 100.0)
        XCTAssertEqual(reloads, 0, "below 104 pt must not trigger yet")

        // Cross 104 pt while fingers are STILL DOWN -> immediate reload!
        _ = send(ctrl, dy: 40, phase: .changed, now: 0.45)
        XCTAssertGreaterThanOrEqual(ctrl.overscrollOffset, 104.0)
        XCTAssertEqual(reloads, 1, "must trigger reload immediately at 104 pt while holding")
        XCTAssertEqual(ctrl.phaseNameForTesting, "refreshing")

        // Pull even further after trigger -> continues stretching with ZERO second reload!
        for i in 0..<10 {
            _ = send(ctrl, dy: 40, phase: .changed, now: 0.46 + Double(i) * 0.01)
        }
        XCTAssertGreaterThan(ctrl.overscrollOffset, 140.0)
        XCTAssertEqual(reloads, 1)

        // Reload starts & finishes while fingers are STILL HELD DOWN -> immediate dismiss to 0!
        let deepPeak = ctrl.overscrollOffset
        ctrl.notifyPageLoadingStateChanged(isLoading: true, now: 0.50)
        ctrl.notifyPageLoadingStateChanged(isLoading: false, now: 0.90)
        XCTAssertEqual(ctrl.phaseNameForTesting, "dismissing")
        ctrl.stepForTesting(at: 0.91)
        XCTAssertEqual(spinner.lastState, .hidden)
        XCTAssertLessThan(ctrl.overscrollOffset, deepPeak, "moves off peak on exact same frame spinner hides")

        // Lingering pull events while still holding must NOT re-pull.
        XCTAssertEqual(send(ctrl, dy: 20, phase: .changed, now: 1.50), .consume)
        ctrl.stepForTesting(at: 1.50)
        XCTAssertEqual(ctrl.overscrollOffset, 0.0, accuracy: 1e-4)
    }

    func testFullPullReleaseRecoilsMonotonicallyTo64HoldAndAutoDismissesAtCap() {
        let (ctrl, _, _, spinner) = makeHarness()
        var reloads = 0
        ctrl.onTriggerRefresh = { reloads += 1 }

        _ = send(ctrl, dy: 64, phase: .began, now: 0.0)
        _ = send(ctrl, dy: 320, phase: .changed, now: 0.40)
        XCTAssertEqual(reloads, 1)
        // Pull further to >150 pt then release.
        _ = send(ctrl, dy: 600, phase: .changed, now: 0.50)
        let peak = ctrl.overscrollOffset
        XCTAssertGreaterThan(peak, 150.0)

        ctrl.notifyPageLoadingStateChanged(isLoading: true, now: 0.42)
        _ = send(ctrl, dy: 0, phase: .ended, now: 0.60)

        var prev = peak
        for stepIdx in 1...40 {
            ctrl.stepForTesting(at: 0.60 + Double(stepIdx) * 0.016)
            XCTAssertLessThanOrEqual(ctrl.overscrollOffset, prev + 1e-6, "recoil must be strictly monotonic")
            XCTAssertGreaterThanOrEqual(ctrl.overscrollOffset, 64.0 - 1e-4, "must never dip below 64 pt hold")
            prev = ctrl.overscrollOffset
        }
        XCTAssertEqual(ctrl.overscrollOffset, 64.0, accuracy: 0.25)

        // Slow server (>2.55 s after trigger at 0.40 s) hits Safari's 2.55 s auto-dismiss cap.
        ctrl.stepForTesting(at: 2.96)
        XCTAssertEqual(ctrl.phaseNameForTesting, "dismissing")
        ctrl.stepForTesting(at: 2.97)
        XCTAssertEqual(spinner.lastState, .hidden)
        ctrl.stepForTesting(at: 3.60)
        XCTAssertEqual(ctrl.overscrollOffset, 0.0, accuracy: 1e-4)
        XCTAssertEqual(ctrl.phaseNameForTesting, "idle")
    }

    func testMomentumBounceNeverTriggersReload() {
        let (ctrl, _, _, _) = makeHarness()
        var reloads = 0
        ctrl.onTriggerRefresh = { reloads += 1 }

        _ = send(ctrl, dy: 20, phase: .began, now: 0.0)
        _ = send(ctrl, dy: 0, phase: .ended, now: 0.05)
        XCTAssertEqual(send(ctrl, dy: 40, phase: [], mom: .began, now: 0.055), .consume)
        let baseAt30ms = NativePullToRefreshController.recoilOffset(from: 20, to: 0, velocity: 0, elapsed: 0.035)
        ctrl.stepForTesting(at: 0.085)
        XCTAssertGreaterThan(ctrl.overscrollOffset, baseAt30ms, "outward momentum must bounce further than zero-velocity recoil")
        ctrl.stepForTesting(at: 0.80)
        XCTAssertEqual(ctrl.overscrollOffset, 0.0, accuracy: 1e-4)
        XCTAssertEqual(reloads, 0)
    }

    func testScrollDownAtTopAndInnerScrollerPassThrough() {
        let (ctrl, _, _, _) = makeHarness()
        XCTAssertEqual(send(ctrl, dy: 0, phase: .mayBegin, now: 0.0), .passThrough)
        XCTAssertEqual(send(ctrl, dy: -20, phase: .began, now: 0.01), .passThrough)
        XCTAssertEqual(send(ctrl, dy: -20, phase: .changed, now: 0.02), .passThrough)
        XCTAssertEqual(send(ctrl, dy: 0, phase: .ended, now: 0.03), .passThrough)
        XCTAssertEqual(ctrl.overscrollOffset, 0.0)

        // Inner scroller (atTop == false) never intercepts upward pull.
        XCTAssertEqual(send(ctrl, dy: 0, phase: .mayBegin, atTop: false, now: 0.10), .passThrough)
        XCTAssertEqual(send(ctrl, dy: 40, phase: .changed, atTop: false, now: 0.11), .passThrough)
        XCTAssertEqual(ctrl.overscrollOffset, 0.0)
    }

    func testDirectTopFlickFollowsPullTensionAndNeverSpikesPastTrigger() {
        let (ctrl, _, _, spinner) = makeHarness()
        var reloads = 0
        ctrl.onTriggerRefresh = { reloads += 1 }

        // Below 64 pt (1:1 zone): zero-delta .began followed by strong .changed bounces smoothly under 64 pt.
        _ = send(ctrl, dy: 10, phase: .began, now: 0.0)
        _ = send(ctrl, dy: 10, phase: .changed, now: 0.0083)
        _ = send(ctrl, dy: 0, phase: .ended, now: 0.0166)
        XCTAssertEqual(send(ctrl, dy: 0, phase: [], mom: .began, now: 0.020), .consume)
        XCTAssertEqual(send(ctrl, dy: 60, phase: [], mom: .changed, now: 0.025), .consume)

        var lowPeak: CGFloat = 0
        for i in 1...40 {
            ctrl.stepForTesting(at: 0.025 + Double(i) * 0.008)
            lowPeak = max(lowPeak, ctrl.overscrollOffset)
        }
        XCTAssertGreaterThan(lowPeak, 28.0, "flick inside 1:1 zone should carry smoothly upward")
        XCTAssertLessThan(lowPeak, 55.0, "flick velocity cap keeps tiny top flick matched to Safari (~35-45 pt)")
        ctrl.stepForTesting(at: 0.90)
        XCTAssertEqual(ctrl.overscrollOffset, 0.0, accuracy: 1e-4)

        // Above 64 pt (0.14 hyperbolic zone): huge 120 Hz momentum flick obeys pull tension and never blasts past 104 pt.
        _ = send(ctrl, dy: 64, phase: .began, now: 1.0)
        _ = send(ctrl, dy: 200, phase: .changed, now: 1.0083)
        let releaseOff = ctrl.overscrollOffset
        XCTAssertGreaterThan(releaseOff, 85.0)
        XCTAssertLessThan(releaseOff, 100.0)
        _ = send(ctrl, dy: 0, phase: .ended, now: 1.0166)
        XCTAssertEqual(send(ctrl, dy: 120, phase: [], mom: .began, now: 1.020), .consume)

        var highPeak: CGFloat = 0
        for i in 1...40 {
            ctrl.stepForTesting(at: 1.020 + Double(i) * 0.008)
            highPeak = max(highPeak, ctrl.overscrollOffset)
        }
        XCTAssertLessThanOrEqual(highPeak, releaseOff + 0.5, "damped momentum past 64 pt must not rocket above release offset")
        XCTAssertLessThan(highPeak, 104.0, "momentum overshoot must never cross 104 pt trigger")
        XCTAssertEqual(reloads, 0)

        ctrl.stepForTesting(at: 1.90)
        XCTAssertEqual(ctrl.overscrollOffset, 0.0, accuracy: 1e-4)
        XCTAssertEqual(spinner.lastState, .hidden)
    }

    func testMidScrollOvershootNeverShowsPassiveGhostSpinner() {
        let (ctrl, _, _, spinner) = makeHarness()

        // Passive Chromium callbacks never paint an unclipped transparent overlay spinner.
        _ = send(ctrl, dy: 20, phase: .began, atTop: false, now: 0.0)
        ctrl.updateOverscroll(90.0, isReloadableWebPage: true, topInset: 52, pageBackground: .white, now: 0.03)
        XCTAssertEqual(ctrl.phaseNameForTesting, "idle")
        XCTAssertEqual(spinner.lastState, .hidden)

        _ = send(ctrl, dy: 0, phase: .ended, atTop: false, now: 0.05)
        XCTAssertEqual(send(ctrl, dy: 80, phase: [], mom: .began, atTop: false, now: 0.06), .passThrough)
        ctrl.updateOverscroll(140.0, isReloadableWebPage: true, topInset: 52, pageBackground: .white, now: 0.10)
        XCTAssertEqual(ctrl.phaseNameForTesting, "idle")
        XCTAssertEqual(spinner.lastState, .hidden)
        XCTAssertFalse(ctrl.isActive)
    }

    func testMidScrollMomentumHandoffOwnsBounceWithSynchronizedSpinnerAndNoReload() {
        let (ctrl, _, _, spinner) = makeHarness()
        var reloads = 0
        ctrl.onTriggerRefresh = { reloads += 1 }

        // Start scrolled down at y = 300, swipe up, lift, then fling across y = 0.
        XCTAssertEqual(
            ctrl.handleScrollDelta(
                deltaX: 0, deltaY: 60, hasPreciseDeltas: true, phase: .began, momentumPhase: [],
                atTop: false, scrollY: 300, canInnerScrollUp: false, isReloadableWebPage: true,
                topInset: 52, viewportHeight: 800, pageBackground: .white, now: 0.0
            ),
            .passThrough
        )
        ctrl.notifyScrollY(240)
        XCTAssertEqual(
            ctrl.handleScrollDelta(
                deltaX: 0, deltaY: 0, hasPreciseDeltas: true, phase: .ended, momentumPhase: [],
                atTop: false, scrollY: 240, canInnerScrollUp: false, isReloadableWebPage: true,
                topInset: 52, viewportHeight: 800, pageBackground: .white, now: 0.0083
            ),
            .passThrough
        )
        XCTAssertEqual(
            ctrl.handleScrollDelta(
                deltaX: 0, deltaY: 120, hasPreciseDeltas: true, phase: [], momentumPhase: .began,
                atTop: false, scrollY: 240, canInnerScrollUp: false, isReloadableWebPage: true,
                topInset: 52, viewportHeight: 800, pageBackground: .white, now: 0.0166
            ),
            .passThrough
        )
        ctrl.notifyScrollY(120)
        XCTAssertEqual(
            ctrl.handleScrollDelta(
                deltaX: 0, deltaY: 90, hasPreciseDeltas: true, phase: [], momentumPhase: .changed,
                atTop: false, scrollY: 120, canInnerScrollUp: false, isReloadableWebPage: true,
                topInset: 52, viewportHeight: 800, pageBackground: .white, now: 0.0249
            ),
            .passThrough
        )
        // While renderer is still at scrollY = 120, MUST pass through (never bounce before reaching top).
        XCTAssertEqual(
            ctrl.handleScrollDelta(
                deltaX: 0, deltaY: 85, hasPreciseDeltas: true, phase: [], momentumPhase: .changed,
                atTop: false, scrollY: 120, canInnerScrollUp: false, isReloadableWebPage: true,
                topInset: 52, viewportHeight: 800, pageBackground: .white, now: 0.0332
            ),
            .passThrough
        )
        // Once renderer actually reports scrollY == 0, terminate Chromium momentum and start native bounce + spinner.
        ctrl.notifyScrollY(0)
        let handoff = ctrl.handleScrollDelta(
            deltaX: 0, deltaY: 85, hasPreciseDeltas: true, phase: [], momentumPhase: .changed,
            atTop: true, scrollY: 0, canInnerScrollUp: false, isReloadableWebPage: true,
            topInset: 52, viewportHeight: 800, pageBackground: .white, now: 0.0415
        )
        XCTAssertEqual(handoff, .endChromiumMomentumAtTop(snapToTop: false))
        XCTAssertEqual(ctrl.phaseNameForTesting, "recoiling")

        var peak: CGFloat = 0
        var sawSpinner = false
        for i in 1...40 {
            ctrl.stepForTesting(at: 0.0415 + Double(i) * 0.008)
            peak = max(peak, ctrl.overscrollOffset)
            if case .pulling(let p, _) = spinner.lastState, p > 0.5 {
                sawSpinner = true
            }
        }
        XCTAssertGreaterThan(peak, 60.0)
        XCTAssertLessThan(peak, 104.0)
        XCTAssertTrue(sawSpinner, "mid-scroll momentum bounce must reveal pull spinner synchronously")
        XCTAssertEqual(reloads, 0)

        // Remaining momentum tail is consumed so Chromium never double-bounces.
        XCTAssertEqual(
            ctrl.handleScrollDelta(
                deltaX: 0, deltaY: 40, hasPreciseDeltas: true, phase: [], momentumPhase: .changed,
                atTop: true, scrollY: 0, canInnerScrollUp: false, isReloadableWebPage: true,
                topInset: 52, viewportHeight: 800, pageBackground: .white, now: 0.05
            ),
            .consume
        )

        ctrl.stepForTesting(at: 0.90)
        XCTAssertEqual(ctrl.overscrollOffset, 0.0, accuracy: 1e-4)
        XCTAssertEqual(spinner.lastState, .hidden)
    }

    func testMidScrollDragHandoffOwnsPullSpinnerWithoutReload() {
        let (ctrl, _, _, spinner) = makeHarness()
        var reloads = 0
        ctrl.onTriggerRefresh = { reloads += 1 }

        _ = ctrl.handleScrollDelta(
            deltaX: 0, deltaY: 30, hasPreciseDeltas: true, phase: .began, momentumPhase: [],
            atTop: false, scrollY: 50, canInnerScrollUp: false, isReloadableWebPage: true,
            topInset: 52, viewportHeight: 800, pageBackground: .white, now: 0.0
        )
        ctrl.notifyScrollY(20)
        // Still 20 px from top -> must pass through so page scrolls all the way to y = 0 first.
        XCTAssertEqual(
            ctrl.handleScrollDelta(
                deltaX: 0, deltaY: 50, hasPreciseDeltas: true, phase: .changed, momentumPhase: [],
                atTop: false, scrollY: 20, canInnerScrollUp: false, isReloadableWebPage: true,
                topInset: 52, viewportHeight: 800, pageBackground: .white, now: 0.02
            ),
            .passThrough
        )
        ctrl.notifyScrollY(0)
        let cross = ctrl.handleScrollDelta(
            deltaX: 0, deltaY: 30, hasPreciseDeltas: true, phase: .changed, momentumPhase: [],
            atTop: true, scrollY: 0, canInnerScrollUp: false, isReloadableWebPage: true,
            topInset: 52, viewportHeight: 800, pageBackground: .white, now: 0.03
        )
        XCTAssertEqual(cross, .cancelChromiumGestureAtTop(snapToTop: false))
        XCTAssertEqual(ctrl.overscrollOffset, 30.0, accuracy: 1e-3)
        if case .pulling(let p, _) = spinner.lastState {
            XCTAssertEqual(p, 30.0 / 104.0, accuracy: 1e-3)
        } else {
            XCTFail("Expected visible pull spinner on mid-scroll drag crossing top")
        }

        // Pulling even further past 104 pt during a mid-scroll drag must NOT trigger accidental reload.
        _ = ctrl.handleScrollDelta(
            deltaX: 0, deltaY: 500, hasPreciseDeltas: true, phase: .changed, momentumPhase: [],
            atTop: true, scrollY: 0, canInnerScrollUp: false, isReloadableWebPage: true,
            topInset: 52, viewportHeight: 800, pageBackground: .white, now: 0.05
        )
        XCTAssertGreaterThan(ctrl.overscrollOffset, 104.0)
        XCTAssertEqual(reloads, 0)
    }

    func testLongMomentumTailAndMayBeginNeverCauseSecondHop() {
        let (ctrl, _, _, spinner) = makeHarness()

        // 1. Direct top pull + release + momentum recoil that settles at ~0.55 s while momentum tail keeps arriving.
        _ = send(ctrl, dy: 40, phase: .began, now: 0.0)
        _ = send(ctrl, dy: 40, phase: .changed, now: 0.0083)
        _ = send(ctrl, dy: 0, phase: .ended, now: 0.0166)
        XCTAssertEqual(send(ctrl, dy: 50, phase: [], mom: .began, now: 0.020), .consume)

        // Recoil settles completely back to idle.
        ctrl.stepForTesting(at: 0.60)
        XCTAssertEqual(ctrl.phaseNameForTesting, "idle")
        XCTAssertEqual(ctrl.overscrollOffset, 0.0, accuracy: 1e-4)

        // Lingering macOS momentum .changed tail at t = 0.65 s MUST be consumed without triggering a second hop.
        XCTAssertEqual(
            ctrl.handleScrollDelta(
                deltaX: 0, deltaY: 20, hasPreciseDeltas: true, phase: [], momentumPhase: .changed,
                atTop: true, scrollY: 0, canInnerScrollUp: false, isReloadableWebPage: true,
                topInset: 52, viewportHeight: 800, pageBackground: .white, now: 0.65
            ),
            .consume
        )
        XCTAssertEqual(ctrl.phaseNameForTesting, "idle")
        XCTAssertEqual(ctrl.overscrollOffset, 0.0, accuracy: 1e-4)
        XCTAssertEqual(spinner.lastState, .hidden)

        // 2. Lightly resting fingers (.mayBegin) mid-momentum followed by a queued .changed MUST NOT re-hop either.
        _ = send(ctrl, dy: 0, phase: .mayBegin, now: 0.70)
        XCTAssertEqual(
            ctrl.handleScrollDelta(
                deltaX: 0, deltaY: 18, hasPreciseDeltas: true, phase: [], momentumPhase: .changed,
                atTop: true, scrollY: 0, canInnerScrollUp: false, isReloadableWebPage: true,
                topInset: 52, viewportHeight: 800, pageBackground: .white, now: 0.705
            ),
            .consume
        )
        XCTAssertEqual(ctrl.phaseNameForTesting, "idle")
        XCTAssertEqual(ctrl.overscrollOffset, 0.0, accuracy: 1e-4)

        // Momentum ends cleanly -> next genuine gesture works normally.
        _ = send(ctrl, dy: 0, phase: [], mom: .ended, now: 0.80)
        _ = send(ctrl, dy: 30, phase: .began, now: 1.00)
        XCTAssertEqual(ctrl.overscrollOffset, 30.0, accuracy: 1e-3)
    }
}
