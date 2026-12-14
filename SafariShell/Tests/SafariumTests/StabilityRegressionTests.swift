import XCTest
import AppKit
@testable import Safarium

/// 2026-11-30 regressions: page-opened tabs, renderer-crash copy, Soft Edge toolbar profile.
@MainActor
final class StabilityRegressionTests: HermeticTestCase {

    // MARK: target=_blank / window.open tabs come to the front (Safari), ⌘-clicks follow the preference

    func testPageOpenedTabActivatesWithoutModifiers() {
        XCTAssertTrue(SafariWindowController.activatesPageOpenedTab(modifiers: [], activatePref: false))
        XCTAssertTrue(SafariWindowController.activatesPageOpenedTab(modifiers: [], activatePref: true))
        XCTAssertTrue(SafariWindowController.activatesPageOpenedTab(modifiers: [.option], activatePref: false))
    }

    func testOneLinkOpenNeverYieldsTwoTabs() {
        var history: [SafariWindowController.OpenRequestRecord] = []
        let url = URL(string: "https://example.com/a")!
        let other = URL(string: "https://example.com/b")!
        func admits(_ u: URL, _ source: String, _ t: CFTimeInterval) -> Bool {
            SafariWindowController.admitsOpenRequest(for: u, source: source, history: &history, now: t)
        }
        XCTAssertTrue(admits(url, "tab", 100.0))
        // Same URL again from another path right after: one user action, so no second tab.
        XCTAssertFalse(admits(url, "runtime", 100.2))
        // A different link opened right away is its own tab.
        XCTAssertTrue(admits(other, "tab", 100.25))
        // Opening the same link deliberately later still works.
        XCTAssertTrue(admits(url, "tab", 100.0 + SafariWindowController.duplicateOpenRequestWindow + 0.05))
    }

    func testCommandShiftClickFollowsPreference() {
        // Chromium reports ⌘⇧-click on a target=_blank link as a foreground tab: ⇧ inverts the preference.
        XCTAssertTrue(SafariWindowController.activatesPageOpenedTab(modifiers: [.command, .shift], activatePref: false))
        XCTAssertFalse(SafariWindowController.activatesPageOpenedTab(modifiers: [.command, .shift], activatePref: true))
        XCTAssertFalse(SafariWindowController.activatesPageOpenedTab(modifiers: [.command], activatePref: false))
        XCTAssertTrue(SafariWindowController.activatesPageOpenedTab(modifiers: [.command], activatePref: true))
    }

    // MARK: repeated renderer crash page

    func testRepeatedRendererCrashCopy() {
        let url = URL(string: "https://www.apple.com/apple-watch-series-12/")!
        let err = BrowserPageLoadError(failedURL: url, errorCode: BrowserPageLoadError.repeatedRendererCrashCode, errorText: "")
        XCTAssertEqual(err.headingText, "A problem repeatedly occurred")
        XCTAssertTrue(err.detailText.contains("https://www.apple.com/apple-watch-series-12"))
        XCTAssertTrue(err.detailText.contains("Reload the page"))
        // Net errors keep Safari's normal copy.
        let net = BrowserPageLoadError(failedURL: url, errorCode: -105, errorText: "")
        XCTAssertEqual(net.headingText, "Safarium Can’t Open the Page")
    }

    // MARK: Soft Edge toolbar: 30pt tint fade (22..52pt), zero overhang into the webview

    func testSoftEdgeProfileStaysInsideTheBand() {
        let h = Double(SafariMetrics.toolbarHeight + ToolbarGlassView.softEdgeExtraHeight)
        XCTAssertEqual(ToolbarGlassView.softEdgeExtraHeight, 0)
        XCTAssertEqual(ToolbarGlassView.softEdgeFadeHeight, 30.0)
        XCTAssertEqual(h, Double(SafariMetrics.toolbarHeight))
        // Solid through y = 22 pt, midpoint 0.5 at y = 37 pt, reaches 0 strictly at y = 52 pt (`0 pt` webview overlap).
        XCTAssertEqual(ToolbarGlassView.softEdgeProfile(atY: 0, bandHeight: h), 1.0)
        XCTAssertEqual(ToolbarGlassView.softEdgeProfile(atY: h - ToolbarGlassView.softEdgeFadeHeight, bandHeight: h), 1.0)
        XCTAssertEqual(ToolbarGlassView.softEdgeProfile(atY: 22, bandHeight: h), 1.0)
        XCTAssertEqual(ToolbarGlassView.softEdgeProfile(atY: 37, bandHeight: h), 0.5, accuracy: 1e-9)
        XCTAssertEqual(ToolbarGlassView.softEdgeProfile(atY: Double(SafariMetrics.toolbarHeight), bandHeight: h), 0.0, accuracy: 1e-9)
        XCTAssertEqual(ToolbarGlassView.softEdgeProfile(atY: h, bandHeight: h), 0.0, accuracy: 1e-9)
        var last = 1.0
        for i in 0...104 {
            let v = ToolbarGlassView.softEdgeProfile(atY: Double(i) * 0.5, bandHeight: h)
            XCTAssertLessThanOrEqual(v, last + 1e-12)
            XCTAssertGreaterThanOrEqual(v, 0)
            last = v
        }
        XCTAssertEqual(ToolbarGlassView.edgeHeight, 0)
    }

    func testSoftEdgeIsIgnoredWhileLiquidGlassIsOn() {
        let s = BrowserSettings.shared
        let (soft, glass) = (s.softEdgeToolbar, s.refractiveGlassToolbar)
        defer { s.softEdgeToolbar = soft; s.refractiveGlassToolbar = glass }
        s.softEdgeToolbar = true
        s.refractiveGlassToolbar = false
        XCTAssertTrue(s.isSoftEdgeToolbarActive)
        s.refractiveGlassToolbar = true
        XCTAssertFalse(s.isSoftEdgeToolbarActive)
    }

    // MARK: scrolling is never blocked during an overshoot (user has had this regress many times)

    func testHorizontalScrollDuringTopOvershootIsNeverBlocked() {
        let engine = ElasticScrollEngine()
        engine.updateMetrics(scrollY: 25, contentHeight: 4000, viewportHeight: 800,
                             canInnerScrollUp: false, canInnerScrollDown: false,
                             isReloadableWebPage: true, isPageLoading: false, resyncEstimate: true)
        // Fling up across the top edge -> bouncing.
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .began, deltaY: 80, timestamp: 100.000))
        // The renderer reports the top; the bounce starts once that frame is on screen.
        engine.updateMetrics(scrollY: 0, contentHeight: 4000, viewportHeight: 800,
                             canInnerScrollUp: false, canInnerScrollDown: false,
                             isReloadableWebPage: true, isPageLoading: false, resyncEstimate: true)
        engine.stepAnimation(at: 100.008)
        engine.stepAnimation(at: 100.016)
        engine.stepAnimation(at: 100.060)
        XCTAssertGreaterThan(engine.currentOverscrollY, 10)

        // Sideways swipe (carousel) mid-bounce: every event reaches the page, the overhang keeps recoiling.
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .mayBegin, deltaX: 0, deltaY: 0, timestamp: 100.066))
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 100.070))
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .changed, deltaX: -20, deltaY: 0, timestamp: 100.078))
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .changed, deltaX: -20, deltaY: -1, timestamp: 100.086))
        XCTAssertTrue(engine.isAnimatingRubberBand, "the vertical overhang must recoil while the page scrolls sideways")
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .ended, deltaX: 0, deltaY: 0, timestamp: 100.094))

        // Sideways momentum mid-bounce also passes through.
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .began, deltaX: -30, deltaY: 0, timestamp: 100.100))
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .changed, deltaX: -20, deltaY: 0, timestamp: 100.108))
        XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .ended, deltaX: 0, deltaY: 0, timestamp: 100.116))
    }

    func testVerticalScrollAwayFromOvershootIsNeverBlocked() {
        // Top and bottom: a flick away from the edge mid-bounce scrolls the page on its first event.
        for (start, flingDY, awayDY) in [(CGFloat(25), CGFloat(80), CGFloat(-18)), (CGFloat(3175), CGFloat(-80), CGFloat(18))] {
            let engine = ElasticScrollEngine()
            engine.updateMetrics(scrollY: start, contentHeight: 4000, viewportHeight: 800,
                                 canInnerScrollUp: false, canInnerScrollDown: false,
                                 isReloadableWebPage: true, isPageLoading: false, resyncEstimate: true)
            XCTAssertFalse(engine.handleMomentumEvent(momentumPhase: .began, deltaY: flingDY, timestamp: 200.000))
            engine.updateMetrics(scrollY: flingDY > 0 ? 0 : 3200, contentHeight: 4000, viewportHeight: 800,
                                 canInnerScrollUp: false, canInnerScrollDown: false,
                                 isReloadableWebPage: true, isPageLoading: false, resyncEstimate: true)
            engine.stepAnimation(at: 200.008)
            engine.stepAnimation(at: 200.016)
            engine.stepAnimation(at: 200.050)
            XCTAssertGreaterThan(abs(engine.currentOverscrollY), 10)
            let before = engine.estimatedScrollY
            XCTAssertFalse(engine.handleDirectTouchEvent(phase: .began, deltaX: 0, deltaY: 0, timestamp: 200.060))
            XCTAssertFalse(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: awayDY, timestamp: 200.068))
            XCTAssertNotEqual(engine.estimatedScrollY, before, "scroll away from the edge must move the page immediately")
        }
    }

    // MARK: pinch to Tab Overview: the zooming page lands exactly on its card, title never under the toolbar

    func testPinchFrameMorphsIntoTheCardWithoutRisingAboveIt() {
        let page = NSRect(x: 0, y: 0, width: 1200, height: 1322)   // tall window (the recorded case)
        let card = NSRect(x: 96, y: 79, width: 381, height: 305)   // card picture rect below its title
        let minRatio = card.width / page.width
        // Start: the page itself. End: exactly the card (no height jump on release or on a pinch-out from the grid).
        XCTAssertEqual(PinchGestureCoordinator.pinchFrame(ratio: 1, posT: 0, page: page, card: card), page)
        let end = PinchGestureCoordinator.pinchFrame(ratio: minRatio, posT: 1, page: page, card: card)
        XCTAssertEqual(end.minX, card.minX, accuracy: 0.001)
        XCTAssertEqual(end.minY, card.minY, accuracy: 0.001)
        XCTAssertEqual(end.width, card.width, accuracy: 0.001)
        XCTAssertEqual(end.height, card.height, accuracy: 0.001)
        // Safari 27.3 pinch: the top edge stays pinned at `page.minY` and descends monotonically to `card.minY`
        // (never rising above `page.minY` or dropping below `card.minY` and climbing back up), while shrinking smoothly.
        var lastHeight = CGFloat.infinity
        var lastMinY = page.minY
        for i in 0...40 {
            let posT = CGFloat(i) / 40
            let ratio = 1 - posT * (1 - minRatio)
            let f = PinchGestureCoordinator.pinchFrame(ratio: ratio, posT: posT, page: page, card: card)
            XCTAssertGreaterThanOrEqual(f.minY, lastMinY - 0.001)
            XCTAssertLessThanOrEqual(f.minY, card.minY + 0.001)
            XCTAssertLessThanOrEqual(f.height, lastHeight + 0.001)
            lastMinY = f.minY
            lastHeight = f.height
        }
    }

    // MARK: crash notice banner

    func testProblemBannerShowsAndDismissesPerTab() {
        let banner = PageProblemBannerView(frame: NSRect(x: 0, y: 0, width: 500, height: 34))
        banner.show(.reloadedAfterCrash, tabID: "a")
        XCTAssertEqual(banner.kind, .reloadedAfterCrash)
        banner.dismiss(kind: .unresponsive)          // other kind: stays
        XCTAssertEqual(banner.kind, .reloadedAfterCrash)
        banner.dismiss(tabID: "b")                    // other tab: stays
        XCTAssertEqual(banner.tabID, "a")
        banner.dismiss(tabID: "a")
        XCTAssertNil(banner.kind)
    }

    // MARK: runtime extension re-enable after loadUnpacked

    func testLiveExtensionLoadReenablesPreviouslyDisabledExtension() throws {
        let mgrURL = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("BrowserCore/src/SXExtensionManager.mm")
        let source = try String(contentsOf: mgrURL, encoding: .utf8)
        XCTAssertTrue(
            source.contains("matched.state !== 'ENABLED'") &&
            source.contains("chrome.management.setEnabled(matched.id, true)"),
            "Op::kLoadUnpacked must re-enable extensions Chromium loaded in persisted DISABLED state"
        )
        XCTAssertTrue(
            source.contains("if (enabled && !success && installPath.length > 0)"),
            "setExtensionWithID:enabled: must fall back to LoadUnpacked when SetEnabled fails"
        )
    }

    // MARK: default document canvas stays white so unstyled / Cloudflare error pages remain legible

    func testDefaultDocumentCanvasBackgroundIsWhite() throws {
        let bridgeURL = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("BrowserCore/src/SafariumEngineBridge.mm")
        let source = try String(contentsOf: bridgeURL, encoding: .utf8)
        XCTAssertTrue(
            source.contains("browserSettings.background_color = CefColorSetARGB(0xFF, 0xFF, 0xFF, 0xFF);"),
            "Blink base background_color must stay opaque white so pages without html/body background-color render legibly"
        )
        XCTAssertFalse(
            source.contains("preferDarkPrepaint"),
            "Setting browserSettings.background_color dark turns unstyled pages dark-on-dark in Dark Mode and Private Browsing"
        )
    }

    // MARK: Soft Edge fixed-header shade gradient

    func testSoftEdgeFixedHeaderTransitionsBetweenTopAndBottomShades() {
        let wasSoft = BrowserSettings.shared.softEdgeToolbar
        let wasRefractive = BrowserSettings.shared.refractiveGlassToolbar
        defer {
            BrowserSettings.shared.softEdgeToolbar = wasSoft
            BrowserSettings.shared.refractiveGlassToolbar = wasRefractive
        }
        BrowserSettings.shared.refractiveGlassToolbar = false
        BrowserSettings.shared.softEdgeToolbar = true

        let view = ToolbarGlassView(orientation: .top, frame: NSRect(x: 0, y: 0, width: 800, height: SafariMetrics.toolbarHeight))
        view.layoutSubtreeIfNeeded()
        let topShade = NSColor(srgbRed: 44.0 / 255.0, green: 104.0 / 255.0, blue: 230.0 / 255.0, alpha: 1.0)
        let headerShade = NSColor(srgbRed: 29.0 / 255.0, green: 111.0 / 255.0, blue: 232.0 / 255.0, alpha: 1.0)
        view.apply(prefersLightInk: true, sampledColor: topShade, fixedHeaderColor: headerShade, animated: false)

        let stops = view.tintGradientColorStopsForTesting
        XCTAssertEqual(stops.count, 12)
        // Top 0..22pt stays black even for a saturated blue page.
        let fadeStartLoc = (Double(SafariMetrics.toolbarHeight) - ToolbarGlassView.headerBlendHeight) / Double(SafariMetrics.toolbarHeight)
        XCTAssertEqual(stops.first!.location, 0.0, accuracy: 0.001)
        XCTAssertEqual(stops.first!.red, 0, accuracy: 0.01)
        XCTAssertEqual(stops[1].location, fadeStartLoc, accuracy: 0.001)
        XCTAssertEqual(stops[1].red, 0, accuracy: 0.01)
        XCTAssertEqual(stops[1].green, 0, accuracy: 0.001)
        XCTAssertEqual(stops[1].blue, 0, accuracy: 0.001)
        // The composite must approach the header monotonically, with no dark stripe.
        let mid = stops[6]
        XCTAssertEqual(mid.red * mid.alpha, 14.5 / 255.0, accuracy: 0.001)
        let composite = stops.map { $0.red * $0.alpha + (29.0 / 255.0) * (1 - $0.alpha) }
        for (a, b) in zip(composite, composite.dropFirst()) {
            XCTAssertLessThanOrEqual(a, b + 0.0001)
        }
        XCTAssertEqual(mid.alpha, 0.60, accuracy: 0.001)
        // Bottom (y = 52pt) arrives at the exact header shade
        XCTAssertEqual(stops.last!.location, 1.0, accuracy: 0.001)
        XCTAssertEqual(stops.last!.red, 29.0 / 255.0, accuracy: 0.01)
        XCTAssertEqual(stops.last!.green, 111.0 / 255.0, accuracy: 0.01)
        XCTAssertEqual(stops.last!.alpha, 1.0, accuracy: 0.001)

        XCTAssertEqual(stops[0].alpha, 0.20, accuracy: 0.001)
        XCTAssertEqual(view.backdropMaskStopsForTesting.last?.alpha, 1)
        view.apply(prefersLightInk: true, sampledColor: headerShade,
                   fixedHeaderColor: headerShade.withAlphaComponent(0.75), animated: false)
        XCTAssertEqual(view.tintGradientColorStopsForTesting.first!.alpha, 0.15, accuracy: 0.001)
        XCTAssertEqual(view.tintGradientColorStopsForTesting.last!.alpha, 0.75, accuracy: 0.001)
        view.apply(prefersLightInk: true, sampledColor: topShade, animated: false)
        view.setScrolling(true)
        XCTAssertLessThan(view.pageTintOpacity, 0.5)
        view.apply(prefersLightInk: true, sampledColor: topShade, fixedHeaderColor: headerShade, animated: false)
        XCTAssertEqual(view.pageTintOpacity, 1)
        view.apply(prefersLightInk: false, sampledColor: NSColor(srgbRed: 1, green: 0.98, blue: 0.88, alpha: 1), animated: false)
        XCTAssertEqual(view.tintGradientColorStopsForTesting[0].blue, 1, accuracy: 0.001)
        XCTAssertLessThan(view.pageTintOpacity, 0.5)
        view.setScrolling(false)
        XCTAssertEqual(view.pageTintOpacity, 1)
        let free = view.tintGradientColorStopsForTesting
        XCTAssertEqual(free.first!.alpha, 0.90, accuracy: 0.001)
        XCTAssertEqual(free.last?.alpha, 0)
        XCTAssertEqual(view.backdropMaskStopsForTesting.last?.alpha, 0)
        for (a, b) in zip(free, free.dropFirst()) {
            XCTAssertGreaterThanOrEqual(a.alpha, b.alpha)
        }
    }
}
