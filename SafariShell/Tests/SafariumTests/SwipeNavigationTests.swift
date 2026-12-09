import XCTest
import AppKit
@testable import Safarium

/// Tests for the two-finger back/forward swipe state machine: gesture admission rules, commit thresholds
/// (35 % progress or a 680 pt/s flick above 10 %) and the commit callback. Events are synthesised from CGEvents with
/// explicit timestamps so velocity is deterministic.
@MainActor
final class SwipeNavigationTests: HermeticTestCase {

    nonisolated(unsafe) private var controller: SwipeNavigationController!
    nonisolated(unsafe) private var stage: NSView!
    nonisolated(unsafe) private var target: NSView!

    override func setUp() {
        super.setUp()
        _ = NSApplication.shared
        stage = NSView(frame: NSRect(x: 0, y: 0, width: 800, height: 600))
        target = NSView(frame: stage.bounds)
        stage.addSubview(target)
        controller = SwipeNavigationController()
        controller.attach(stageView: stage, targetPageView: target)
        controller.canGoBack = { true }
        controller.canGoForward = { true }
        controller.snapshotForDirection = { _ in nil }
    }

    override func tearDown() {
        controller.cancelImmediately()
        controller = nil
        stage = nil
        target = nil
        super.tearDown()
    }

    /// Builds a trackpad scroll event. `phase` uses CoreGraphics scroll-phase values
    /// (began = 1, changed = 2, ended = 4, cancelled = 8); `momentum` uses momentum-phase values (began = 1, continue = 2, end = 3).
    private func scrollEvent(dx: Double, dy: Double = 0, time: Double, phase: Int64 = 0, momentum: Int64 = 0,
                             precise: Bool = true) throws -> NSEvent {
        guard let cg = CGEvent(scrollWheelEvent2Source: nil, units: precise ? .pixel : .line,
                               wheelCount: 2, wheel1: Int32(dy), wheel2: Int32(dx), wheel3: 0) else {
            throw XCTSkip("cannot synthesize scroll event")
        }
        cg.setIntegerValueField(.scrollWheelEventScrollPhase, value: phase)
        cg.setIntegerValueField(.scrollWheelEventMomentumPhase, value: momentum)
        cg.timestamp = UInt64(time * 1_000_000_000)
        guard let event = NSEvent(cgEvent: cg) else { throw XCTSkip("cannot wrap CGEvent") }
        return event
    }

    // MARK: Admission

    func testIdleControllerIsNotTracking() {
        XCTAssertFalse(controller.isTrackingOrAnimating)
    }

    func testDiscreteWheelNeverStartsSwipe() throws {
        let e = try scrollEvent(dx: 30, time: 1, phase: 1, precise: false)
        XCTAssertFalse(controller.handleScrollWheel(e))
        XCTAssertFalse(controller.isTrackingOrAnimating)
    }

    func testVerticalDominantGestureIsNotASwipe() throws {
        let e = try scrollEvent(dx: 3, dy: 10, time: 1, phase: 1)
        XCTAssertFalse(controller.handleScrollWheel(e))
    }

    func testSmallHorizontalJitterIsNotASwipe() throws {
        let e = try scrollEvent(dx: 6.0, time: 1, phase: 1)
        XCTAssertFalse(controller.handleScrollWheel(e), "|dx| must reach horizontalStartThreshold (10 pt)")
    }

    func testDiagonalScrollDoesNotTriggerSwipe() throws {
        let e = try scrollEvent(dx: 14, dy: 9, time: 1, phase: 1)
        XCTAssertFalse(controller.handleScrollWheel(e))
        XCTAssertFalse(controller.isTrackingOrAnimating)
    }

    func testSteadyVerticalScrollWithSmallPerFrameDeltasDoesNotTriggerCompositorSwipe() throws {
        controller.useCompositorOverscrollStart = true
        for i in 0..<8 {
            let phase: Int64 = i == 0 ? 1 : 2
            let e = try scrollEvent(dx: 0.6, dy: 1.5, time: 1.0 + Double(i) * 0.008, phase: phase)
            XCTAssertFalse(controller.handleScrollWheel(e))
        }
        controller.handleCompositorHorizontalOverscroll(accumulatedX: 12.0, deltaX: 2.0)
        XCTAssertFalse(controller.isTrackingOrAnimating, "Vertical 120 Hz scroll must lock out compositor horizontal swipe")
    }

    func testVerticalScrollThenHorizontalDriftStaysLockedForTouch() throws {
        XCTAssertFalse(controller.handleScrollWheel(try scrollEvent(dx: 0, dy: 12, time: 1.0, phase: 1)))
        XCTAssertFalse(controller.handleScrollWheel(try scrollEvent(dx: 40, dy: 0, time: 1.02, phase: 2)))
        XCTAssertFalse(controller.isTrackingOrAnimating, "Once a touch commits to Y scroll, later horizontal drift must not start a swipe")
    }

    func testCompositorHorizontalOverscrollRequiresMinimumDistanceAndHorizontalDominance() throws {
        controller.useCompositorOverscrollStart = true
        XCTAssertFalse(controller.handleScrollWheel(try scrollEvent(dx: 5, dy: 0, time: 1.0, phase: 1)))
        controller.handleCompositorHorizontalOverscroll(accumulatedX: 5, deltaX: 5)
        XCTAssertFalse(controller.isTrackingOrAnimating, "Small horizontal overscroll below threshold must not trigger swipe")

        XCTAssertFalse(controller.handleScrollWheel(try scrollEvent(dx: 7, dy: 1, time: 1.01, phase: 2)))
        controller.handleCompositorHorizontalOverscroll(accumulatedX: 12, deltaX: 7)
        XCTAssertTrue(controller.isTrackingOrAnimating, "Deliberate horizontal swipe past threshold must trigger compositor swipe")
    }

    func testBackSwipeBlockedWithoutHistory() throws {
        controller.canGoBack = { false }
        let e = try scrollEvent(dx: 30, time: 1, phase: 1)
        XCTAssertFalse(controller.handleScrollWheel(e))
        XCTAssertFalse(controller.isTrackingOrAnimating)
    }

    func testForwardSwipeBlockedWithoutForwardHistory() throws {
        controller.canGoForward = { false }
        let e = try scrollEvent(dx: -30, time: 1, phase: 1)
        XCTAssertFalse(controller.handleScrollWheel(e))
        XCTAssertFalse(controller.isTrackingOrAnimating)
    }

    func testRightwardSwipeWithHistoryStartsTracking() throws {
        let e = try scrollEvent(dx: 20, time: 1, phase: 1)
        XCTAssertTrue(controller.handleScrollWheel(e))
        XCTAssertTrue(controller.isTrackingOrAnimating)
    }

    func testMomentumEventCannotStartSwipe() throws {
        let e = try scrollEvent(dx: 30, time: 1, momentum: 2)
        XCTAssertFalse(controller.handleScrollWheel(e))
    }

    func testWithoutAttachedViewsSwipeIsRefused() throws {
        let bare = SwipeNavigationController()
        bare.canGoBack = { true }
        let e = try scrollEvent(dx: 30, time: 1, phase: 1)
        _ = bare.handleScrollWheel(e)
        XCTAssertFalse(bare.isTrackingOrAnimating)
    }

    // MARK: Commit rules

    func testFullDragPastThirtyPercentCommitsBack() throws {
        var committed: [SwipeNavigationController.Direction] = []
        controller.onCommitNavigation = { committed.append($0) }
        XCTAssertTrue(controller.handleScrollWheel(try scrollEvent(dx: 10, time: 1.0, phase: 1)))
        XCTAssertTrue(controller.handleScrollWheel(try scrollEvent(dx: 300, time: 1.1, phase: 2)))
        // 310 pt / 800 pt = 0.39 progress
        XCTAssertTrue(controller.handleScrollWheel(try scrollEvent(dx: 0, time: 1.2, phase: 4)))
        spinRunLoop(0.6)
        XCTAssertEqual(committed.count, 1)
        XCTAssertEqual(committed.first, .back)
        XCTAssertFalse(controller.isTrackingOrAnimating)
    }

    func testSlowShortDragCancelsWithoutCommit() throws {
        var committed: [SwipeNavigationController.Direction] = []
        controller.onCommitNavigation = { committed.append($0) }
        _ = controller.handleScrollWheel(try scrollEvent(dx: 10, time: 1.0, phase: 1))
        // 70 pt / 800 = 0.0875 progress, velocity = (60 / 0.1) * 0.45 = 270 pt/s (< 520)
        _ = controller.handleScrollWheel(try scrollEvent(dx: 60, time: 1.1, phase: 2))
        _ = controller.handleScrollWheel(try scrollEvent(dx: 0, time: 1.2, phase: 4))
        spinRunLoop(0.6)
        XCTAssertTrue(committed.isEmpty)
        XCTAssertFalse(controller.isTrackingOrAnimating)
    }

    func testFastFlickCommitsAboveTenPercentProgress() throws {
        var committed: [SwipeNavigationController.Direction] = []
        controller.onCommitNavigation = { committed.append($0) }
        _ = controller.handleScrollWheel(try scrollEvent(dx: 10, time: 1.0, phase: 1))
        // 85 pt / 800 = 0.10625 progress; velocity = (75 / 0.01) * 0.45 = 3375 pt/s (>= 680)
        _ = controller.handleScrollWheel(try scrollEvent(dx: 75, time: 1.01, phase: 2))
        _ = controller.handleScrollWheel(try scrollEvent(dx: 0, time: 1.02, phase: 4))
        spinRunLoop(0.6)
        XCTAssertEqual(committed, [.back])
    }

    func testFlickBelowTenPercentDoesNotCommitEvenWhenFast() throws {
        var committed: [SwipeNavigationController.Direction] = []
        controller.onCommitNavigation = { committed.append($0) }
        _ = controller.handleScrollWheel(try scrollEvent(dx: 10, time: 1.0, phase: 1))
        // 60 pt / 800 = 0.075 progress: below 10 % minimum flick progress
        _ = controller.handleScrollWheel(try scrollEvent(dx: 50, time: 1.01, phase: 2))
        _ = controller.handleScrollWheel(try scrollEvent(dx: 0, time: 1.02, phase: 4))
        spinRunLoop(0.6)
        XCTAssertTrue(committed.isEmpty)
    }

    func testForwardSwipeCommitsOnLeftwardDrag() throws {
        var committed: [SwipeNavigationController.Direction] = []
        controller.onCommitNavigation = { committed.append($0) }
        _ = controller.handleScrollWheel(try scrollEvent(dx: -10, time: 1.0, phase: 1))
        _ = controller.handleScrollWheel(try scrollEvent(dx: -300, time: 1.1, phase: 2))
        _ = controller.handleScrollWheel(try scrollEvent(dx: 0, time: 1.2, phase: 4))
        spinRunLoop(0.6)
        XCTAssertEqual(committed, [.forward])
    }

    func testMomentumAfterTrackingFinalisesSwipe() throws {
        XCTAssertTrue(controller.handleScrollWheel(try scrollEvent(dx: 20, time: 1.0, phase: 1)))
        XCTAssertTrue(controller.handleScrollWheel(try scrollEvent(dx: 0, time: 1.05, momentum: 2)))
        spinRunLoop(0.6)
        XCTAssertFalse(controller.isTrackingOrAnimating)
    }

    func testResidualMomentumIsSwallowedWhileAnimating() throws {
        _ = controller.handleScrollWheel(try scrollEvent(dx: 20, time: 1.0, phase: 1))
        _ = controller.handleScrollWheel(try scrollEvent(dx: 0, time: 1.05, phase: 4))
        XCTAssertTrue(controller.isTrackingOrAnimating)
        XCTAssertTrue(controller.handleScrollWheel(try scrollEvent(dx: 50, time: 1.06, momentum: 2)),
                      "momentum from the committed gesture is consumed")
        spinRunLoop(0.6)
    }

    func testCancelImmediatelyReturnsToIdle() throws {
        _ = controller.handleScrollWheel(try scrollEvent(dx: 20, time: 1.0, phase: 1))
        XCTAssertTrue(controller.isTrackingOrAnimating)
        controller.cancelImmediately()
        XCTAssertFalse(controller.isTrackingOrAnimating)
    }

    func testBackCommitPromotesUnderlayAboveTargetBeforeNavigation() throws {
        var underlayIndexAtCommit: Int?
        var targetIndexAtCommit: Int?
        var underlayZAtCommit: CGFloat?
        var targetTransformIsIdentityAtCommit: Bool = false

        controller.onCommitNavigation = { [weak self] dir in
            guard dir == .back, let self else { return }
            let subs = self.stage.subviews
            targetIndexAtCommit = subs.firstIndex(where: { $0 === self.target })
            if let underIdx = subs.firstIndex(where: { $0 is SwipeSnapshotLayerView }) {
                underlayIndexAtCommit = underIdx
                underlayZAtCommit = subs[underIdx].layer?.zPosition
            }
            if let t = self.target.layer?.transform {
                targetTransformIsIdentityAtCommit = CATransform3DIsIdentity(t)
            }
        }

        XCTAssertTrue(controller.handleScrollWheel(try scrollEvent(dx: 10, time: 1.0, phase: 1)))
        XCTAssertTrue(controller.handleScrollWheel(try scrollEvent(dx: 300, time: 1.1, phase: 2)))
        XCTAssertTrue(controller.handleScrollWheel(try scrollEvent(dx: 0, time: 1.2, phase: 4)))
        spinRunLoop(0.6)

        let uIdx = try XCTUnwrap(underlayIndexAtCommit, "underlay snapshot must remain attached on commit")
        let tIdx = try XCTUnwrap(targetIndexAtCommit, "target view must remain in stage")
        XCTAssertGreaterThan(uIdx, tIdx, "underlay snapshot must be promoted above targetPageView before navigation commits")
        XCTAssertGreaterThan(underlayZAtCommit ?? 0, 0, "promoted underlay must carry elevated zPosition above Chromium CALayerHost")
        XCTAssertTrue(targetTransformIsIdentityAtCommit, "target transform must reset to identity atomically with overlay promotion")
        XCTAssertTrue(controller.isHoldingCommittedSnapshot)

        controller.finishTransitionRevealIfNeeded(fromBFCache: true)
        XCTAssertFalse(controller.isHoldingCommittedSnapshot)
        XCTAssertEqual(stage.subviews.count, 1, "all swipe overlays must be removed on reveal")
    }

    func testEdgeShadowStaysFlushWithTargetAfterLayoutPass() throws {
        // Put the stage in a real offscreen NSWindow so Core Animation renders the full layer tree.
        let win = NSWindow(
            contentRect: NSRect(x: -2000, y: -2000, width: 400, height: 300),
            styleMask: [.borderless],
            backing: .buffered,
            defer: false
        )
        stage.frame = NSRect(x: 0, y: 0, width: 400, height: 300)
        target.frame = stage.bounds
        target.wantsLayer = true
        target.layer?.backgroundColor = NSColor.white.cgColor
        win.contentView = stage
        win.orderBack(nil)
        defer { win.orderOut(nil) }

        // Trigger a back swipe with initialDeltaX = 12 pt, then run AppKit's layout pass.
        // Setting `grad.frame = bounds` while `grad.transform` is non-identity shifts `grad.position.x`
        // left by 12 pt, detaching the shadow from the sliding page's leading edge for the entire swipe.
        XCTAssertTrue(controller.handleScrollWheel(try scrollEvent(dx: 12, time: 1.0, phase: 1)))
        stage.needsLayout = true
        for v in stage.subviews { v.needsLayout = true }
        stage.layoutSubtreeIfNeeded()

        XCTAssertTrue(controller.handleScrollWheel(try scrollEvent(dx: 68, time: 1.02, phase: 2)))
        CATransaction.flush()

        // Find the 24pt-wide edge shadow view whose sublayer is the CAGradientLayer.
        guard let shadowView = stage.subviews.first(where: { abs($0.frame.width - 24.0) < 0.5 }),
              let gradLayer = shadowView.layer?.sublayers?.first(where: { $0 is CAGradientLayer }) else {
            XCTFail("Expected SwipeEdgeShadowView with CAGradientLayer")
            return
        }
        let targetLeftX = target.layer?.frame.minX ?? -1
        let shadowRightInStage = shadowView.frame.minX + gradLayer.frame.maxX
        XCTAssertEqual(targetLeftX, 80.0, accuracy: 0.01)
        XCTAssertEqual(shadowRightInStage, targetLeftX, accuracy: 0.01,
                       "Edge shadow right edge must stay flush with target leading edge after layout()")
    }
}
