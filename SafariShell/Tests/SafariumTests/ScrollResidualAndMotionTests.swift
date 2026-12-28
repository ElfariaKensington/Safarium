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

    func testFastScrollSkipsNearIdenticalCardsButResamplesOnSettleAndUndock() throws {
        let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        let source = try String(contentsOf: root.appendingPathComponent("BrowserCore/src/SXHelperMain.mm"), encoding: .utf8)
        let detector = try XCTUnwrap(source.range(of: "function installReadOnlyFixedHeaderDetector()"))
        let start = try XCTUnwrap(source.range(of: "let lastKey = '';", range: detector.upperBound..<source.endIndex))
        let end = try XCTUnwrap(source.range(of: "let rafPending = false;", range: start.upperBound..<source.endIndex))
        let ctx = try XCTUnwrap(JSContext())
        ctx.evaluateScript("""
            var now = 0, calls = 0, reports = [], color = 255, docked = false;
            const performance = { now: () => now }, sxTopInset = { px: 0 };
            const window = { scrollY: 100, getComputedStyle: () => ({backgroundColor:'rgb(255,255,255)'}) };
            const bar = {};
            const document = {body:{}, documentElement:{}, elementsFromPoint: () => docked ? [bar] : []};
            function reportPageBg(r,g,b,edge) { if (edge) reports.push(Math.round(r*255)); }
            \(source[start.lowerBound..<end.lowerBound])
            isQualifyingFixedBar = () => [20,20,20,1];
            probeEdgeContentColor = () => { calls++; return [color,color,color]; };
            probeFixedHeader(false);
            color = 244;
            now = 40; probeFixedHeader(true);
            now = 160; probeFixedHeader(true);
            now = 200; probeFixedHeader(false);
            docked = true; now = 240; probeFixedHeader(true);
            docked = false; color = 80; now = 280; probeFixedHeader(true);
        """)
        XCTAssertNil(ctx.exception)
        XCTAssertEqual(ctx.evaluateScript("calls")?.toInt32(), 4)
        XCTAssertEqual(ctx.evaluateScript("reports.join(',')")?.toString(), "255,244,-255,80")
    }

    func testOffscreenDrawerDoesNotUndockHeaderWhenSidebarNarrowsViewport() throws {
        let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        let source = try String(contentsOf: root.appendingPathComponent("BrowserCore/src/SXHelperMain.mm"), encoding: .utf8)
        let detector = try XCTUnwrap(source.range(of: "function installReadOnlyFixedHeaderDetector()"))
        let start = try XCTUnwrap(source.range(of: "let lastKey = '';", range: detector.upperBound..<source.endIndex))
        let end = try XCTUnwrap(source.range(of: "let rafPending = false;", range: start.upperBound..<source.endIndex))
        let ctx = try XCTUnwrap(JSContext())
        ctx.evaluateScript("""
            const reported = [], bar = {}, sxTopInset = {px: 0}, performance = {now: () => 0};
            let left = -240;
            const drawer = {tagName:'DIV', getBoundingClientRect: () =>
                ({left, right:left+240, top:-120, bottom:848, width:240, height:968})};
            const window = {scrollY:0, getComputedStyle: () => ({backgroundColor:'rgb(255, 255, 255)'})};
            const document = {body:{},documentElement:{clientWidth:908},
                elementsFromPoint: x => x < 50 ? [drawer,bar] : [bar]};
            function reportFixedHeader(active) { reported.push(active); }
            \(source[start.lowerBound..<end.lowerBound])
            isQualifyingFixedBar = node => node === bar ? [15,15,15,1] : null;
            probeFixedHeader(false);
            left = 0; probeFixedHeader(false);
            left = -240; probeFixedHeader(true);
        """)
        XCTAssertNil(ctx.exception)
        XCTAssertEqual(ctx.evaluateScript("reported.join(',')")?.toString(), "true,false,true")
    }

    func testPinchSharesPanAndResizeFrameAndPublishesIdleOnce() throws {
        let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        let source = try String(contentsOf: root.appendingPathComponent("BrowserCore/src/SXHelperMain.mm"), encoding: .utf8)
        let start = try XCTUnwrap(source.range(of: "let lastX = -1, lastY = -1, lastH = -1"))
        let end = try XCTUnwrap(source.range(of: "let lastOverscrollTarget", range: start.upperBound..<source.endIndex))
        let ctx = try XCTUnwrap(JSContext())
        ctx.evaluateScript("""
            let now = 0, frames = [], timers = [], reports = [];
            const performance = {now: () => now}, sxTopInset = {};
            const window = {innerHeight: 600, innerWidth: 800, visualViewport: {scale: 1}};
            const document = {
                scrollingElement: {scrollHeight: 600, scrollWidth: 800},
                hidden: false,
                listeners: {},
                addEventListener(type, listener) { this.listeners[type] = listener; }
            };
            const lastCanUp = false, lastCanDown = false, lastCanInnerLeft = false, lastCanInnerRight = false;
            function requestAnimationFrame(fn) { frames.push(fn); }
            function setTimeout(fn, delay) { return timers.push(fn); }
            const offsets = [];
            function reportMetrics(y,h,s,pinching,vh,up,down,left,right,consumes,x) {
                reports.push(pinching);
                offsets.push(x);
            }
            \(source[start.lowerBound..<end.lowerBound])
            emitMetrics(false, true);
            for (now of [10, 80, 140]) {
                window.visualViewport.scale += 0.1;
                window.visualViewport.offsetLeft = now;
                scheduleMetrics(); scheduleMetrics(); frames.shift()();
            }
        """)
        XCTAssertNil(ctx.exception)
        XCTAssertEqual(ctx.evaluateScript("frames.length")?.toInt32(), 0)
        XCTAssertEqual(ctx.evaluateScript("timers.length")?.toInt32(), 1)
        ctx.evaluateScript("now = 150; timers.shift()();")
        XCTAssertEqual(ctx.evaluateScript("frames.length")?.toInt32(), 0)
        ctx.evaluateScript("now = 280; timers.shift()(); frames.shift()();")
        XCTAssertNil(ctx.exception)
        XCTAssertEqual(ctx.evaluateScript("offsets.join(',')")?.toString(), "0,10,80,140,140")
        XCTAssertEqual(ctx.evaluateScript("reports.join(',')")?.toString(), "false,true,true,true,false")

        ctx.evaluateScript("document.hidden = true; window.visualViewport.offsetLeft = 160; scheduleMetrics(); scheduleMetrics();")
        XCTAssertEqual(ctx.evaluateScript("frames.length")?.toInt32(), 0)
        ctx.evaluateScript("document.hidden = false; document.listeners.visibilitychange();")
        XCTAssertEqual(ctx.evaluateScript("frames.length")?.toInt32(), 1)
        ctx.evaluateScript("scheduleMetrics(); frames.shift()();")
        XCTAssertNil(ctx.exception)
        XCTAssertEqual(ctx.evaluateScript("frames.length")?.toInt32(), 0)
        XCTAssertEqual(ctx.evaluateScript("offsets.join(',')")?.toString(), "0,10,80,140,140,160")
        XCTAssertEqual(ctx.evaluateScript("reports.join(',')")?.toString(), "false,true,true,true,false,false")
    }

    func testLateImageOnlyRechecksVisibleEdgeWhileIdle() throws {
        let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        let source = try String(contentsOf: root.appendingPathComponent("BrowserCore/src/SXHelperMain.mm"), encoding: .utf8)
        let start = try XCTUnwrap(source.range(of: "let loadedImages = new Set();"))
        let end = try XCTUnwrap(source.range(of: "window.addEventListener('load', scheduleProbe", range: start.upperBound..<source.endIndex))
        let ctx = try XCTUnwrap(JSContext())
        ctx.evaluateScript("""
            let load, frames = [], moving = false, zoom = false, probes = 0, reads = 0;
            let lastEdgeKey = 'none', lastKey = '';
            const sxTopInset = {px: 52, isScrolling: () => moving};
            const document = {addEventListener: (_, f) => load = f}, window = {innerWidth: 800};
            function requestAnimationFrame(f) { frames.push(f); }
            function headerOutsideViewport() { return zoom; }
            function queueProbe(full) { if (full) probes++; }
            function image(top) {
                load({target: {tagName:'IMG', naturalWidth:1080, isConnected:true,
                    getBoundingClientRect() { reads++; return {left:100, right:700, top, bottom:900}; }}});
            }
            \(source[start.lowerBound..<end.lowerBound])
            moving = true; image(0); moving = false;
            zoom = true; image(0); frames.shift()(); zoom = false;
            image(120); image(0);
            if (reads || frames.length !== 1) throw Error('unexpected image layout work');
            frames.shift()();
        """)
        XCTAssertNil(ctx.exception)
        XCTAssertEqual(ctx.evaluateScript("probes")?.toInt32(), 1)
        XCTAssertEqual(ctx.evaluateScript("lastEdgeKey")?.toString(), "")
    }

    func testHeaderProbeCoalescesViewportEventsAndRechecksAfterPinch() throws {
        let root = URL(fileURLWithPath: #filePath).deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        let source = try String(contentsOf: root.appendingPathComponent("BrowserCore/src/SXHelperMain.mm"), encoding: .utf8)
        let start = try XCTUnwrap(source.range(of: "let rafPending = false;\n          let scrollSettleTimer"))
        let end = try XCTUnwrap(source.range(of: "function scheduleMutationProbe()", range: start.upperBound..<source.endIndex))
        let ctx = try XCTUnwrap(JSContext())
        ctx.evaluateScript("""
            var now = 0, frames = [], probes = [], timer, zoom = false;
            var lastKey = '', lastPageBgKey = '', lastEdgeKey = '';
            const window = { devicePixelRatio: 2 };
            const performance = { now: () => now };
            const sxTopInset = { isScrolling: () => true, noteScroll: () => {} };
            function requestAnimationFrame(f) { frames.push(f); }
            function setTimeout(f) { timer = f; return 1; }
            var reads = 0;
            function headerOutsideViewport() { reads++; return zoom; }
            function notify() {}
            function probeFixedHeader(fast) { probes.push(fast); }
            function paint() { frames.splice(0).forEach(f => f()); }
            \(source[start.lowerBound..<end.lowerBound])
            for (now = 0; now < 120; now += 8) {
                const before = reads;
                scheduleScrollProbe(); scheduleScrollProbe(); scheduleProbe();
                if (reads !== before) throw Error("synchronous viewport read during scroll");
                paint();
            }
            now += 100; timer(); paint();
            zoom = true; scheduleScrollProbe(); scheduleProbe(); paint();
            zoom = false; scheduleProbe(); scheduleScrollProbe(); paint();
        """)
        XCTAssertNil(ctx.exception)
        // 3 throttled scroll probes, 1 settle probe, 1 entering-zoom boundary probe, 1 leaving-zoom boundary probe.
        XCTAssertEqual(ctx.evaluateScript("probes.join(',')")?.toString(), "true,true,true,false,false,false")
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

    /// Root and inner-scroller elastic overscroll are owned natively at 120Hz by the patched Chromium compositor.
    /// `SXHelperMain.mm` must never force `overscroll-behavior-y: none` on `documentElement`.
    func testRootOverscrollBehaviorIsOwnedNativelyByCompositor() throws {
        let helperURL = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("BrowserCore/src/SXHelperMain.mm")
        let source = try String(contentsOf: helperURL, encoding: .utf8)
        XCTAssertTrue(source.contains("function syncRootBlinkOverscroll(_allowInner) {}"))
        XCTAssertTrue(source.contains("function disableRootBlinkOverscroll() {}"))
        XCTAssertFalse(source.contains("html:not([data-sx-inner-ob]){overscroll-behavior-y:none !important;}"))
    }
}
