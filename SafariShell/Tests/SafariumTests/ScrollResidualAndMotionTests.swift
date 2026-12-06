import XCTest
import AppKit
import JavaScriptCore
@testable import Safarium

@MainActor
final class ScrollResidualAndMotionTests: HermeticTestCase {
    private func wheelEvent(deltaY: Int32) -> NSEvent? {
        guard let cg = CGEvent(scrollWheelEvent2Source: nil, units: .pixel, wheelCount: 1, wheel1: deltaY, wheel2: 0, wheel3: 0) else { return nil }
        cg.setIntegerValueField(.scrollWheelEventIsContinuous, value: 1)  // what a trackpad produces (precise point deltas)
        return NSEvent(cgEvent: cg)
    }

    func testResidualScrollEventCarriesOnlyTheRemainder() throws {
        let original = try XCTUnwrap(wheelEvent(deltaY: -90))
        XCTAssertEqual(original.scrollingDeltaY, -90, accuracy: 0.5)
        let residual = SafariWindowController.scrollEvent(original, withVerticalPointDelta: -22)
        XCTAssertEqual(residual.scrollingDeltaY, -22, accuracy: 0.5)
        XCTAssertEqual(original.scrollingDeltaY, -90, accuracy: 0.5, "the original event must not be mutated")
    }

    func testResidualScrollEventWithNegligibleDeltaReturnsOriginal() throws {
        let original = try XCTUnwrap(wheelEvent(deltaY: -40))
        XCTAssertTrue(SafariWindowController.scrollEvent(original, withVerticalPointDelta: 0.001) === original)
    }

    func testEngineExposesAndClearsResidualAfterCrossingZero() {
        let engine = ElasticScrollEngine()
        engine.updateMetrics(scrollY: 0, contentHeight: 2000, viewportHeight: 800, canInnerScrollUp: false, canInnerScrollDown: false, isReloadableWebPage: true, isPageLoading: false)
        XCTAssertTrue(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 30))
        let stretchedOverscroll = engine.currentOverscrollY
        XCTAssertGreaterThan(stretchedOverscroll, 2.0)
        // WebKit unwinds opposing stretch 1:1 in screen space and forwards the remaining delta.
        XCTAssertFalse(engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -50))
        XCTAssertEqual(engine.currentOverscrollY, 0, accuracy: 0.001)
        XCTAssertEqual(engine.takeResidualForwardDeltaY() ?? 0, -(50 - stretchedOverscroll), accuracy: 0.02)
        XCTAssertNil(engine.takeResidualForwardDeltaY(), "the residual is consumed exactly once")
    }

    func testReduceMotionOverrideIsHonoured() {
        MotionPreference.overrideForTesting = true
        XCTAssertTrue(MotionPreference.reduced)
        MotionPreference.overrideForTesting = false
        XCTAssertFalse(MotionPreference.reduced)
        MotionPreference.overrideForTesting = nil
    }

    func testCustomizeSheetPresentsInFinalStateUnderReduceMotion() {
        MotionPreference.overrideForTesting = true
        defer { MotionPreference.overrideForTesting = nil }
        let sheet = CustomizeToolbarSheetView(frame: NSRect(x: 0, y: 0, width: 900, height: 600))
        sheet.present(extensions: [], hiddenExtensionIDs: [], isDark: false)
        spinRunLoop(0.1)  // no 0.36 s animation to wait for
        XCTAssertEqual(sheet.subviews.first?.alphaValue ?? 1, 1, accuracy: 0.01)
        sheet.dismiss(animated: true)
        XCTAssertTrue(sheet.isHidden, "dismiss must be immediate under Reduce Motion")
    }

    func testOpaqueInnerScrollSurfaceIgnoresLightDomCustomElementsLikeYouTube() throws {
        let helperURL = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent() // SafariumTests
            .deletingLastPathComponent() // Tests
            .deletingLastPathComponent() // SafariShell
            .deletingLastPathComponent() // SafariX
            .appendingPathComponent("BrowserCore/src/SXHelperMain.mm")
        let source = try String(contentsOf: helperURL, encoding: .utf8)

        // Ensure horizontal-only or stale managedObElements never leave root Blink overscroll enabled.
        XCTAssertFalse(source.contains("syncRootBlinkOverscroll(managedObElements.size > 0)"))
        XCTAssertFalse(source.contains("syncRootBlinkOverscroll(nextScrollers.length > 0 || managedObElements.size > 0)"))

        guard let startRange = source.range(of: "function isOpaqueInnerScrollSurface(el, isLeaf) {"),
              let endRange = source.range(of: "\n        function refreshCachedInnerScrollState(", range: startRange.upperBound..<source.endIndex) else {
            XCTFail("Could not locate isOpaqueInnerScrollSurface in SXHelperMain.mm")
            return
        }
        let fnSource = String(source[startRange.lowerBound..<endRange.lowerBound])

        let ctx = try XCTUnwrap(JSContext())
        ctx.evaluateScript("""
            var window = {
                getComputedStyle: function(el) { return el._cs || { position: 'static', zIndex: 'auto' }; }
            };
            \(fnSource)
        """)
        XCTAssertNil(ctx.exception, "JS syntax error: \(String(describing: ctx.exception))")

        // 1. YouTube Polymer <ytd-mini-guide-renderer> (fixed, light-DOM children) must NEVER be opaque.
        let ytRailAncestor = ctx.evaluateScript("""
            isOpaqueInnerScrollSurface({
                nodeType: 1, tagName: 'YTD-MINI-GUIDE-RENDERER', shadowRoot: null,
                childElementCount: 4, childNodes: [{}], textContent: 'Home Shorts',
                hasAttribute: () => false,
                getBoundingClientRect: () => ({ width: 72, height: 800 }),
                _cs: { position: 'fixed', zIndex: '2028' }
            }, false);
        """)?.toBool()
        XCTAssertEqual(ytRailAncestor, false)

        let ytRailLeaf = ctx.evaluateScript("""
            isOpaqueInnerScrollSurface({
                nodeType: 1, tagName: 'YTD-MINI-GUIDE-RENDERER', shadowRoot: null,
                childElementCount: 4, childNodes: [{}], textContent: 'Home Shorts',
                hasAttribute: () => false,
                getBoundingClientRect: () => ({ width: 72, height: 800 }),
                _cs: { position: 'fixed', zIndex: '2028' }
            }, true);
        """)?.toBool()
        XCTAssertEqual(ytRailLeaf, false)

        // 2. Real closed shadow-DOM overlay host (Bitwarden menu: empty light DOM, leaf hit, fixed) stays opaque.
        let bwHost = ctx.evaluateScript("""
            isOpaqueInnerScrollSurface({
                nodeType: 1, tagName: 'BITWARDEN-AUTOFILL-MENU', shadowRoot: null,
                childElementCount: 0, childNodes: [], textContent: '',
                hasAttribute: () => false,
                getBoundingClientRect: () => ({ width: 240, height: 220 }),
                _cs: { position: 'fixed', zIndex: '2147483647' }
            }, true);
        """)?.toBool()
        XCTAssertEqual(bwHost, true)

        // 3. Same-origin non-scrollable iframe must NOT be opaque; cross-origin iframe stays opaque.
        let nonScrollableIframe = ctx.evaluateScript("""
            isOpaqueInnerScrollSurface({
                nodeType: 1, tagName: 'IFRAME',
                contentDocument: { scrollingElement: { scrollHeight: 100, clientHeight: 100, scrollWidth: 300, clientWidth: 300 } }
            }, true);
        """)?.toBool()
        XCTAssertEqual(nonScrollableIframe, false)

        let crossOriginIframe = ctx.evaluateScript("""
            isOpaqueInnerScrollSurface({
                nodeType: 1, tagName: 'IFRAME',
                get contentDocument() { throw new Error('cross-origin'); }
            }, true);
        """)?.toBool()
        XCTAssertEqual(crossOriginIframe, true)
    }

    /// YouTube rewrites `<html style>` (font-size, --ytd-vtm-* variables). That used to drop the root
    /// `overscroll-behavior-y: none` while a cached flag claimed it was still set, so Chromium's own root rubber-band
    /// ran on top of the native bounce on fast flings and the overscroll gutter painted over the fixed masthead.
    func testRootOverscrollBehaviorSurvivesPageRewritingHtmlStyle() throws {
        let helperURL = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("BrowserCore/src/SXHelperMain.mm")
        let source = try String(contentsOf: helperURL, encoding: .utf8)
        guard let start = source.range(of: "        let rootAllowInnerElasticity = null;"),
              let end = source.range(of: "\n        function disableRootBlinkOverscroll()", range: start.upperBound..<source.endIndex) else {
            XCTFail("Could not locate syncRootBlinkOverscroll in SXHelperMain.mm")
            return
        }
        let fnSource = String(source[start.lowerBound..<end.lowerBound])
        let ctx = try XCTUnwrap(JSContext())
        ctx.evaluateScript("""
            var writes = 0, observers = [];
            function Style() { this.props = {}; }
            Style.prototype.getPropertyValue = function(p) { return this.props[p] ? this.props[p].v : ''; };
            Style.prototype.getPropertyPriority = function(p) { return this.props[p] ? this.props[p].pr : ''; };
            Style.prototype.setProperty = function(p, v, pr) { writes++; this.props[p] = { v: v, pr: pr || '' }; };
            var root = { style: new Style() };
            var document = { documentElement: root };
            function MutationObserver(cb) { this.cb = cb; }
            MutationObserver.prototype.observe = function(el, opts) { observers.push(this); };
            function pageRewritesStyle() { root.style = new Style(); observers.forEach(function(o) { o.cb([]); }); }
            \(fnSource)
        """)
        XCTAssertNil(ctx.exception, "JS syntax error: \(String(describing: ctx.exception))")
        func value() -> String? { ctx.evaluateScript("root.style.getPropertyValue('overscroll-behavior-y')")?.toString() }
        func writes() -> Int32 { ctx.evaluateScript("writes")?.toInt32() ?? -1 }

        ctx.evaluateScript("syncRootBlinkOverscroll(false)")
        XCTAssertEqual(value(), "none")
        XCTAssertEqual(writes(), 1)
        ctx.evaluateScript("syncRootBlinkOverscroll(false)")
        XCTAssertEqual(writes(), 1, "an unchanged value must not be rewritten (root style invalidation per wheel tick)")

        // The page wipes the inline style: the observer restores `none` right away...
        ctx.evaluateScript("pageRewritesStyle()")
        XCTAssertEqual(value(), "none")
        XCTAssertEqual(ctx.evaluateScript("root.style.getPropertyPriority('overscroll-behavior-y')")?.toString(), "important")
        // ...and a direct sync re-applies it too, even though the wanted value did not change.
        ctx.evaluateScript("root.style = new Style(); syncRootBlinkOverscroll(false)")
        XCTAssertEqual(value(), "none")
        XCTAssertEqual(ctx.evaluateScript("observers.length")?.toInt32(), 1, "observe the root element once")

        // Inner-scroller elasticity still switches the root to auto, and a rewrite keeps that choice.
        ctx.evaluateScript("syncRootBlinkOverscroll(true)")
        XCTAssertEqual(value(), "auto")
        ctx.evaluateScript("pageRewritesStyle()")
        XCTAssertEqual(value(), "auto")

        // Verify the stylesheet backup rule keeps root `overscroll-behavior-y: none !important` synchronously
        // whenever `data-sx-inner-ob` is absent, even during inline `<html style>` attribute rewrites.
        XCTAssertTrue(source.contains("html:not([data-sx-inner-ob]){overscroll-behavior-y:none !important;}"))
    }
}
