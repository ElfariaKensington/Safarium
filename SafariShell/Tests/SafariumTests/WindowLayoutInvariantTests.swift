import XCTest
import AppKit
@testable import Safarium

/// Window chrome invariants, resize behaviour, and the pure rubber-band / velocity / optical-pinch math used by the
/// window controller. Windows are never ordered on screen.
@MainActor
final class WindowLayoutInvariantTests: T8WindowTestCase {

    private func win(_ wc: SafariWindowController) -> NSWindow {
        guard let w = wc.window else { fatalError("controller has no window") }
        return w
    }

    private func contentSize(_ wc: SafariWindowController) -> NSSize {
        win(wc).contentView?.frame.size ?? .zero
    }

    private func setContent(_ wc: SafariWindowController, _ w: CGFloat, _ h: CGFloat) {
        win(wc).setContentSize(NSSize(width: w, height: h))
        win(wc).contentView?.layoutSubtreeIfNeeded()
    }

    // MARK: - Window chrome

    func testPinchUndocksFixedHeaderUntilViewportReturnsToBaseScale() throws {
        let settings = BrowserSettings.shared
        let oldRefractive = settings.refractiveGlassToolbar
        defer { settings.refractiveGlassToolbar = oldRefractive }
        settings.refractiveGlassToolbar = false
        let (wc, _) = makeWindow()
        let tab = try XCTUnwrap(openTabs(wc, count: 1).first as? T8SpyTab)
        let frost = try XCTUnwrap(t8Mirror(wc, "toolbarFrostView") as? ToolbarGlassView)
        tab.scrollY = 500
        tab.fixedHeaderColor = .blue
        wc.tabEngine(tab, didUpdateFixedHeaderColor: .blue)
        XCTAssertTrue(frost.isShowingFixedHeader)
        XCTAssertEqual(frost.tintGradientColorStopsForTesting.last?.alpha ?? 0, 1, accuracy: 0.001)

        tab.pageScale = 1.5
        wc.tabEngine(tab, didUpdatePageScale: 1.5, isPinching: true)
        XCTAssertFalse(frost.isShowingFixedHeader)
        XCTAssertLessThan(frost.tintGradientColorStopsForTesting.last?.alpha ?? 1, 1)
        wc.tabEngine(tab, didUpdateFixedHeaderColor: .blue)
        wc.tabEngine(tab, didUpdatePageScale: 1.5, isPinching: false)
        XCTAssertFalse(frost.isShowingFixedHeader)

        tab.pageScale = 1
        wc.tabEngine(tab, didUpdatePageScale: 1, isPinching: false)
        XCTAssertTrue(frost.isShowingFixedHeader)
        XCTAssertEqual(frost.tintGradientColorStopsForTesting.last?.alpha ?? 0, 1, accuracy: 0.001)
    }

    func testMinSizeMatchesSafariMetrics() {
        let (wc, _) = makeWindow()
        XCTAssertEqual(win(wc).minSize.width, SafariMetrics.minWindowWidth)
        XCTAssertGreaterThanOrEqual(win(wc).minSize.height, SafariMetrics.minWindowHeight, "frame minimum includes the titlebar strip")
        XCTAssertEqual(SafariMetrics.minWindowWidth, 834)
        XCTAssertEqual(SafariMetrics.minWindowHeight, 460)
    }

    func testInitialWindowFitsDefaultMetrics() {
        let (wc, _) = makeWindow()
        XCTAssertLessThanOrEqual(win(wc).frame.width, SafariMetrics.defaultWindowWidth + 0.5)
        XCTAssertLessThanOrEqual(win(wc).frame.height, SafariMetrics.defaultWindowHeight + 0.5)
        XCTAssertGreaterThanOrEqual(win(wc).frame.width, SafariMetrics.minWindowWidth)
    }

    func testWindowIsOpaqueWithWhiteBackground() {
        let (wc, _) = makeWindow()
        XCTAssertTrue(win(wc).isOpaque)
        XCTAssertTrue(win(wc).backgroundColor == .white)
    }

    func testWindowUsesUnifiedToolbarWithIconOnlyDisplay() {
        let (wc, _) = makeWindow()
        XCTAssertEqual(win(wc).toolbarStyle, .unified)
        XCTAssertEqual(win(wc).toolbar?.identifier, "SafariumUnifiedToolbar")
        XCTAssertEqual(win(wc).toolbar?.displayMode, .iconOnly)
        XCTAssertFalse(win(wc).toolbar?.allowsUserCustomization ?? true)
    }

    func testWindowTitlebarIsTransparentFullSizeContent() {
        let (wc, _) = makeWindow()
        XCTAssertTrue(win(wc).titlebarAppearsTransparent)
        XCTAssertTrue(win(wc).styleMask.contains(.fullSizeContentView))
        XCTAssertEqual(win(wc).titleVisibility, .hidden)
        XCTAssertEqual(win(wc).titlebarSeparatorStyle, .none)
    }

    func testWindowIsNotRestorableAndSupportsFullScreen() {
        let (wc, _) = makeWindow()
        XCTAssertFalse(win(wc).isRestorable)
        XCTAssertTrue(win(wc).collectionBehavior.contains(.fullScreenPrimary))
    }

    func testWindowIsSafariWindowThatCanBecomeKeyAndMain() {
        let (wc, _) = makeWindow()
        XCTAssertTrue(win(wc) is SafariWindow)
        XCTAssertTrue(win(wc).canBecomeKey)
        XCTAssertTrue(win(wc).canBecomeMain)
    }

    func testWindowIsDelegatedToController() {
        let (wc, _) = makeWindow()
        XCTAssertTrue((win(wc).delegate as AnyObject?) === wc)
    }

    func testNormalWindowIsNotPrivateTitle() {
        let (wc, _) = makeWindow()
        XCTAssertEqual(win(wc).title, "Safarium")
    }

    // MARK: - Resize

    func testResizeToRegularSizeIsHonoured() {
        let (wc, _) = makeWindow()
        setContent(wc, 1000, 700)
        XCTAssertEqual(contentSize(wc).width, 1000, accuracy: 0.5)
        XCTAssertEqual(contentSize(wc).height, 700, accuracy: 0.5)
    }

    func testResizeCanWidenPastDefaultWidth() {
        let (wc, _) = makeWindow()
        let w = win(wc)
        w.setFrameOrigin(NSPoint(x: -30000, y: -30000))
        w.orderBack(nil)
        setContent(wc, 2000, 900)
        XCTAssertEqual(contentSize(wc).width, 2000, accuracy: 0.5, "window must widen freely without hidden width caps")
        w.close()
    }

    func testResizeBelowDeclaredMinimumWidthClampsToDeclaredWidth() {
        let (wc, _) = makeWindow()
        setContent(wc, 700, 600)
        XCTAssertEqual(contentSize(wc).width, SafariMetrics.minWindowWidth, accuracy: 1.0)
    }

    func testResizeWithCurrentMinimumWidthLeavesWindowUsable() {
        let (wc, _) = makeWindow()
        setContent(wc, 834, 600)
        XCTAssertGreaterThanOrEqual(contentSize(wc).width, 834 - 0.5)
    }

    func testActiveTabContentFollowsWindowResize() {
        let (wc, eng) = makeWindow()
        _ = openTabs(wc, count: 1)
        setContent(wc, 1100, 760)
        let host = t8Mirror(wc, "webContentHost") as? NSView
        let tabView = eng.created.first?.contentView
        XCTAssertNotNil(host)
        XCTAssertEqual(tabView?.frame.size.width ?? -1, host?.bounds.width ?? -2, accuracy: 0.5)
        XCTAssertEqual(tabView?.frame.size.height ?? -1, host?.bounds.height ?? -2, accuracy: 0.5)
    }

    func testEveryTabViewIsResizedNotOnlyActive() {
        let (wc, eng) = makeWindow()
        _ = openTabs(wc, count: 3, activateLast: true)
        setContent(wc, 1050, 720)
        let host = t8Mirror(wc, "webContentHost") as? NSView
        for tab in eng.created {
            XCTAssertEqual(tab.contentView.frame.width, host?.bounds.width ?? -1, accuracy: 0.5)
        }
    }

    func testResizeWithNoTabsDoesNotCrash() {
        let (wc, _) = makeWindow()
        setContent(wc, 900, 600)
        setContent(wc, 1200, 800)
        XCTAssertEqual(wc.openTabCount, 0)
    }

    // MARK: - Constraint conflicts

    func testVerticalRailWidthConstraintDoesNotConflictWhileHidden() {
        let (wc, _) = makeWindow()
        _ = openTabs(wc, count: 2)
        win(wc).contentView?.layoutSubtreeIfNeeded()
        let rail = t8Mirror(wc, "verticalTabRailWidthConstraint") as? NSLayoutConstraint
        XCTAssertNotNil(rail)
        // The rail collapses to width 0 (required); its scroll view's trailing constraint must therefore not be required,
        // otherwise AppKit logs an unsatisfiable-constraint break on every launch.
        let railView = t8Mirror(wc, "verticalTabRailView") as? NSView
        let scrollTrailing = railView?.constraints.filter {
            $0.firstItem is NSScrollView && $0.firstAttribute == .trailing && ($0.constant == 0 || $0.constant == -1)
        } ?? []
        XCTAssertFalse(scrollTrailing.isEmpty)
        XCTAssertTrue(scrollTrailing.allSatisfy { $0.priority < .required })

    }

    // MARK: - Rubber-band math

    func testRubberBandIsZeroForNonPositiveOverflowOrDimension() {
        XCTAssertEqual(PinchGestureCoordinator.rubberBand(0, dimension: 100), 0)
        XCTAssertEqual(PinchGestureCoordinator.rubberBand(-5, dimension: 100), 0)
        XCTAssertEqual(PinchGestureCoordinator.rubberBand(10, dimension: 0), 0)
        XCTAssertEqual(PinchGestureCoordinator.rubberBand(10, dimension: -3), 0)
    }

    func testRubberBandKnownValueAtOverflowEqualToDimension() {
        // (1 - 1/(1*0.55 + 1)) * 100 = 100 * 0.55/1.55
        XCTAssertEqual(PinchGestureCoordinator.rubberBand(100, dimension: 100), 35.48387, accuracy: 0.0001)
    }

    func testRubberBandIsMonotonicInOverflow() {
        let values = [1, 5, 10, 50, 100, 1000].map { PinchGestureCoordinator.rubberBand(CGFloat($0), dimension: 100) }
        for (a, b) in zip(values, values.dropFirst()) {
            XCTAssertLessThan(a, b)
        }
    }

    func testRubberBandStaysBelowDimension() {
        for overflow in [0.001, 1, 1e3, 1e6, 1e9] {
            XCTAssertLessThan(PinchGestureCoordinator.rubberBand(CGFloat(overflow), dimension: 50), 50)
        }
    }

    func testRubberBandApproachesDimensionForHugeOverflow() {
        XCTAssertGreaterThan(PinchGestureCoordinator.rubberBand(1_000_000, dimension: 100), 99.9)
    }

    func testRubberBandIsScaleInvariantInDimension() {
        let base = PinchGestureCoordinator.rubberBand(30, dimension: 100)
        let scaled = PinchGestureCoordinator.rubberBand(60, dimension: 200)
        XCTAssertEqual(scaled, base * 2, accuracy: 0.0001)
    }

    func testRubberBandIsPositiveForTinyPositiveOverflow() {
        XCTAssertGreaterThan(PinchGestureCoordinator.rubberBand(0.0001, dimension: 100), 0)
    }

    // MARK: - Velocity math

    func testUnitVelocityZeroWhenWidthDeltaWithinTwoPoints() {
        let from = NSRect(x: 0, y: 0, width: 100, height: 50)
        XCTAssertEqual(PinchGestureCoordinator.unitVelocity(widthVelocity: 40, from: from, to: NSRect(x: 0, y: 0, width: 101, height: 50), cap: 4), 0)
        XCTAssertEqual(PinchGestureCoordinator.unitVelocity(widthVelocity: 40, from: from, to: NSRect(x: 0, y: 0, width: 102, height: 50), cap: 4), 0)
        XCTAssertEqual(PinchGestureCoordinator.unitVelocity(widthVelocity: 40, from: from, to: NSRect(x: 0, y: 0, width: 98, height: 50), cap: 4), 0)
    }

    func testUnitVelocityNonZeroJustAboveTwoPoints() {
        let from = NSRect(x: 0, y: 0, width: 100, height: 50)
        let v = PinchGestureCoordinator.unitVelocity(widthVelocity: 10, from: from, to: NSRect(x: 0, y: 0, width: 102.5, height: 50), cap: 4)
        XCTAssertEqual(v, 10.0 / 2.5, accuracy: 0.0001)
    }

    func testUnitVelocityScalesWidthVelocityByWidthChange() {
        let from = NSRect(x: 0, y: 0, width: 100, height: 50)
        let to = NSRect(x: 0, y: 0, width: 200, height: 50)
        XCTAssertEqual(PinchGestureCoordinator.unitVelocity(widthVelocity: 50, from: from, to: to, cap: 4), 0.5, accuracy: 0.0001)
    }

    func testUnitVelocityIsCappedAbove() {
        let from = NSRect(x: 0, y: 0, width: 100, height: 50)
        let to = NSRect(x: 0, y: 0, width: 200, height: 50)
        XCTAssertEqual(PinchGestureCoordinator.unitVelocity(widthVelocity: 1000, from: from, to: to, cap: 4), 4, accuracy: 0.0001)
    }

    func testUnitVelocityIsFlooredAtMinusSix() {
        let from = NSRect(x: 0, y: 0, width: 100, height: 50)
        let to = NSRect(x: 0, y: 0, width: 200, height: 50)
        XCTAssertEqual(PinchGestureCoordinator.unitVelocity(widthVelocity: -1000, from: from, to: to, cap: 4), -6, accuracy: 0.0001)
    }

    func testUnitVelocityPositiveWhenShrinkingWithNegativeVelocity() {
        let from = NSRect(x: 0, y: 0, width: 200, height: 50)
        let to = NSRect(x: 0, y: 0, width: 100, height: 50)
        XCTAssertEqual(PinchGestureCoordinator.unitVelocity(widthVelocity: -25, from: from, to: to, cap: 4), 0.25, accuracy: 0.0001)
    }

    func testUnitVelocityIgnoresHeightChanges() {
        let from = NSRect(x: 0, y: 0, width: 100, height: 10)
        let to = NSRect(x: 0, y: 0, width: 200, height: 900)
        XCTAssertEqual(PinchGestureCoordinator.unitVelocity(widthVelocity: 50, from: from, to: to, cap: 4), 0.5, accuracy: 0.0001)
    }

    // MARK: - Optical pinch ratio (no overview geometry: zero-size page/card)

    func testOpticalPinchOpeningAtZeroAccumIsFullSize() {
        let wc = OpticalPinchProbe()
        XCTAssertEqual(wc.computeOpticalPinchRatio(accum: 0, opening: true), 1.0, accuracy: 0.0001)
    }

    func testOpticalPinchClosingAtZeroAccumIsMinimumRatio() {
        let wc = OpticalPinchProbe()
        let minRatio = wc.computeOpticalPinchRatio(accum: 0, opening: false)
        XCTAssertGreaterThanOrEqual(minRatio, 0.12)
        XCTAssertLessThanOrEqual(minRatio, 0.9)
    }

    func testOpticalPinchNeverFallsBelowEightPercent() {
        let wc = OpticalPinchProbe()
        let r = wc.computeOpticalPinchRatio(accum: -1000, opening: true)
        XCTAssertGreaterThanOrEqual(r, 0.08)
        XCTAssertLessThan(r, wc.computeOpticalPinchRatio(accum: 0, opening: false), "overshoot below the minimum rubber-bands, it does not jump past it")
    }

    func testOpticalPinchOvershootAboveOneRubberBands() {
        let wc = OpticalPinchProbe()
        let r = wc.computeOpticalPinchRatio(accum: 1, opening: true)
        XCTAssertGreaterThan(r, 1.0)
        XCTAssertLessThan(r, 1.065, "overshoot is capped by the 0.065 rubber-band dimension")
    }

    func testOpticalPinchRatioIsMonotonicWhenOpening() {
        let wc = OpticalPinchProbe()
        let a = wc.computeOpticalPinchRatio(accum: 0.0, opening: true)
        let b = wc.computeOpticalPinchRatio(accum: 0.1, opening: true)
        let c = wc.computeOpticalPinchRatio(accum: 0.2, opening: true)
        XCTAssertLessThan(a, b)
        XCTAssertLessThan(b, c)
    }

    func testTabOverviewDoesNotSpawnMissingBackOrForwardButtons() {
        let (wc, eng) = makeWindow()
        let w = win(wc)
        w.setFrameOrigin(NSPoint(x: -30000, y: -30000))
        w.orderBack(nil)
        defer { w.close() }
        _ = openTabs(wc, count: 1)
        let tab = eng.created[0]
        let bfCluster = t8Mirror(wc, "backForwardCluster") as? NSView
        func findCapsule(in root: NSView?) -> GlassActionCapsule? {
            guard let root else { return nil }
            if let c = root as? GlassActionCapsule { return c }
            for sub in root.subviews {
                if let hit = findCapsule(in: sub) { return hit }
            }
            return nil
        }
        let bfCapsule = findCapsule(in: bfCluster)
        let backBtn = bfCapsule?.button(for: "back")
        let fwdBtn = bfCapsule?.button(for: "forward")
        XCTAssertNotNil(bfCluster)
        XCTAssertNotNil(backBtn)
        XCTAssertNotNil(fwdBtn)

        // 1. Neither back nor forward exists -> entering Tab Overview must NOT spawn them.
        tab.canGoBack = false
        tab.canGoForward = false
        wc.toggleTabOverview()
        spinRunLoop(0.05)
        XCTAssertTrue(bfCluster?.isHidden ?? false)
        XCTAssertTrue(backBtn?.isHidden ?? false)
        XCTAssertTrue(fwdBtn?.isHidden ?? false)

        // Exit overview and wait for closeAnimated (~0.34-0.55s) to settle.
        wc.toggleTabOverview()
        spinRunLoop(0.75)

        // 2. Only back exists in Compact mode -> ONLY Back `<` appears (Forward `>` stays hidden until canGoForward),
        //    and the overview hides the navigation cluster until dismissal.
        tab.canGoBack = true
        tab.canGoForward = false
        wc.tabEngine(tab, didChangeLoading: false, canGoBack: true, canGoForward: false)
        XCTAssertFalse(bfCluster?.isHidden ?? true)
        XCTAssertFalse(backBtn?.isHidden ?? true)
        XCTAssertTrue(backBtn?.isEnabled ?? false)
        XCTAssertTrue(fwdBtn?.isHidden ?? false, "Forward must stay hidden in Compact mode until canGoForward is true")

        wc.toggleTabOverview()
        // The toolbar takes its overview look once the zoom has landed (restyling mid-zoom dropped its frames).
        spinRunLoop(0.75)
        XCTAssertTrue(bfCluster?.isHidden ?? false)
        XCTAssertTrue(backBtn?.isHidden ?? false)
        XCTAssertFalse(backBtn?.isEnabled ?? true, "Existent Back button must become inactive in Tab Overview")
        XCTAssertTrue(fwdBtn?.isHidden ?? false, "Tab Overview must not spawn Forward when only Back existed")

        // 3. Exiting overview re-enables existent Back button while keeping Forward hidden until forward history exists.
        wc.toggleTabOverview()
        spinRunLoop(0.75)
        XCTAssertFalse(bfCluster?.isHidden ?? true)
        XCTAssertFalse(backBtn?.isHidden ?? true)
        XCTAssertTrue(backBtn?.isEnabled ?? false)
        XCTAssertTrue(fwdBtn?.isHidden ?? false)

        // 4. Once Forward history exists, BOTH `< | >` appear together (`15_fwd_appear.png`).
        tab.canGoForward = true
        wc.tabEngine(tab, didChangeLoading: false, canGoBack: true, canGoForward: true)
        XCTAssertFalse(backBtn?.isHidden ?? true)
        XCTAssertFalse(fwdBtn?.isHidden ?? true)
        XCTAssertTrue(fwdBtn?.isEnabled ?? false)
    }

    func testNativeTopContentInsetUsesAppKitPointsAtZoomAndAvoidsDoubleSubtractingViewport() {
        let eng = T8SpyEngine()
        let (wc, _) = makeWindow(engine: eng)
        _ = openTabs(wc, count: 1)
        let tab = eng.created[0]
        let baseInset = tab.appliedTopContentInsets.last ?? SafariMetrics.toolbarHeight
        XCTAssertGreaterThanOrEqual(baseInset, SafariMetrics.toolbarHeight)

        // 1. Legacy fallback mode (`usesNativeTopContentInset == false`): CSS inset divides by pageZoomFactor.
        tab.usesNativeTopContentInset = false
        wc.zoomInActiveTab()
        let zoom1 = tab.pageZoomFactor
        XCTAssertGreaterThan(zoom1, 1.01)
        let legacyInset = tab.appliedTopContentInsets.last ?? -1
        XCTAssertEqual(legacyInset, (baseInset / CGFloat(zoom1)).rounded(), accuracy: 1.0)

        // 2. Native Chromium inset mode (`usesNativeTopContentInset == true`): AppKit DIP inset stays unscaled by page zoom.
        tab.usesNativeTopContentInset = true
        wc.zoomInActiveTab()
        let zoom2 = tab.pageZoomFactor
        XCTAssertGreaterThan(zoom2, zoom1)
        let nativeInset = tab.appliedTopContentInsets.last ?? -1
        XCTAssertEqual(nativeInset, baseInset.rounded(), accuracy: 0.5,
                       "Native top content inset must pass AppKit points without dividing by page zoom")

        // 3. Once Blink reports unobstructed `viewportHeight` (`hostHeight - baseInset`),
        //    `syncElasticMetrics` must NOT subtract `baseInset` a second time.
        wc.resetZoomActiveTab()
        setContent(wc, 1200, 800)
        tab.viewportHeight = 800 - baseInset
        tab.contentHeight = 2000
        wc.tabEngine(tab, didUpdateScrollY: 0, contentHeight: 2000)
        let scroller = t8Mirror(wc, "webViewportScrollerView") as? WebViewportScrollerView
        XCTAssertNotNil(scroller)
        wc.tabEngine(tab, didUpdateScrollY: 2000 - (800 - baseInset), contentHeight: 2000)
        XCTAssertEqual(scroller?.frame.height ?? 0, 800 - baseInset, accuracy: 0.5)
    }

    func testPageProblemBannerSitsAboveWebViewAndUpdatesTopInset() throws {
        let eng = T8SpyEngine()
        let (wc, _) = makeWindow(engine: eng)
        _ = openTabs(wc, count: 1)
        let tab = eng.created[0]
        setContent(wc, 1200, 800)

        let banner = try XCTUnwrap(t8Mirror(wc, "pageProblemBanner") as? PageProblemBannerView)
        let mainPane = try XCTUnwrap(t8Mirror(wc, "mainPaneView") as? NSView)
        let contentStage = try XCTUnwrap(t8Mirror(wc, "contentStageView") as? NSView)
        let scroller = try XCTUnwrap(t8Mirror(wc, "webViewportScrollerView") as? WebViewportScrollerView)
        XCTAssertTrue(banner.superview === mainPane, "problem banner must live in mainPaneView chrome stack, not inside contentStageView over the webview")
        XCTAssertFalse(banner.isDescendant(of: contentStage))
        XCTAssertTrue(banner.isHidden)

        let baseInset = try XCTUnwrap(tab.appliedTopContentInsets.last)
        let baseScrollerH = scroller.frame.height

        wc.tabEngine(tab, renderProcessDidChangeResponsiveness: false)
        win(wc).contentView?.layoutSubtreeIfNeeded()

        XCTAssertFalse(banner.isHidden)
        XCTAssertEqual(banner.frame.height, PageProblemBannerView.barHeight, accuracy: 0.5)
        let shownInset = try XCTUnwrap(tab.appliedTopContentInsets.last)
        XCTAssertEqual(shownInset, baseInset + PageProblemBannerView.barHeight, accuracy: 0.5)
        XCTAssertEqual(scroller.frame.height, baseScrollerH - PageProblemBannerView.barHeight, accuracy: 0.5)
        // AppKit mainPaneView is bottom-up: web content starts below banner.frame.minY (`800 - shownInset`).
        XCTAssertEqual(800 - banner.frame.minY, shownInset, accuracy: 0.5)

        wc.tabEngine(tab, renderProcessDidChangeResponsiveness: true)
        win(wc).contentView?.layoutSubtreeIfNeeded()

        XCTAssertTrue(banner.isHidden)
        let restoredInset = try XCTUnwrap(tab.appliedTopContentInsets.last)
        XCTAssertEqual(restoredInset, baseInset, accuracy: 0.5)
        XCTAssertEqual(scroller.frame.height, baseScrollerH, accuracy: 0.5)
    }
}

/// The optical pinch curve now lives on `PinchGestureCoordinator`; with an empty overview (zero-size page/card) it
/// uses the minimum card ratio, which is what these tests pin down.
private struct OpticalPinchProbe {
    let coordinator = PinchGestureCoordinator()
    let overview = TabOverviewView()
    func computeOpticalPinchRatio(accum: CGFloat, opening: Bool) -> CGFloat {
        coordinator.computeOpticalPinchRatio(accum: accum, opening: opening, overview: overview)
    }
}
