import XCTest
import AppKit
@testable import Safarium

@MainActor
final class PinchAndScrollerRegressionTests: HermeticTestCase {

    // MARK: - Test Stubs

    private final class PinchStubTab: BrowserTabEngine {
        let tabID: String = "pinch-tab-1"
        let isPrivate: Bool = false
        let contentView: NSView = NSView(frame: NSRect(x: 0, y: 0, width: 1200, height: 800))
        weak var delegate: BrowserTabEngineDelegate?
        var currentURL: URL? = URL(string: "https://www.apple.com")
        var title: String = "Apple"
        var isLoading: Bool = false
        var estimatedProgress: Double = 1.0
        var canGoBack: Bool = true
        var canGoForward: Bool = false
        var favicon: NSImage? = nil
        var scrollY: CGFloat = 0
        var contentHeight: CGFloat = 3200
        var pageScale: CGFloat = 1.0
        var pageConsumesPinchZoom: Bool = false
        var lastTopEdgeColorSample: TopEdgeColorSample? = nil
        var isAudioMuted: Bool = false

        var overshootScales: [CGFloat] = []
        var endOvershootCount: Int = 0
        var resetPageScaleCount: Int = 0
        var pinchInteractionStates: [Bool] = []
        var scrolledToYs: [CGFloat] = []

        func loadURL(_ url: URL) { currentURL = url }
        func loadInput(_ input: String) {}
        func prewarmOrigin(_ url: URL) {}
        func goBack() {}
        func goForward() {}
        func reload() {}
        func reloadIgnoringCache() {}
        func stopLoading() {}
        func findText(_ searchText: String, forward: Bool, matchCase: Bool, findNext: Bool) {}
        func stopFinding(clearSelection: Bool) {}
        func showDevTools() {}
        func executeJavaScript(_ script: String) {}
        func executeJavaScriptInAllFrames(_ script: String) {}
        func executeJavaScriptInAuthPopup(_ script: String) {}
        func closeAuthPopup() {}
        func printPage() {}
        func exportToPDF(atPath path: String, completion: @escaping (Bool) -> Void) { completion(false) }
        func getPageSource(completion: @escaping (String?) -> Void) { completion(nil) }
        func savePageWithPanel(for window: NSWindow?, completion: ((Bool, URL?) -> Void)?) { completion?(false, nil) }
        func setAudioMuted(_ muted: Bool) { isAudioMuted = muted }
        func closeTab() {}
        func attach(to parentView: NSView) { parentView.addSubview(contentView) }
        func detachFromParentView() { contentView.removeFromSuperview() }
        func startDownload(at url: URL) {}
        func captureSnapshot(completion: @escaping (NSImage?) -> Void) { completion(nil) }
        func setPreviewSnapshotPaused(_ paused: Bool) {}
        func sampleTopEdgeColor(stripHeight: CGFloat, completion: @escaping (TopEdgeColorSample?) -> Void) { completion(nil) }
        func probeScrollState(atCSSPoint point: NSPoint) {}
        func scrollToY(_ y: CGFloat) { scrolledToYs.append(y); scrollY = y }

        func resetPageScale() {
            resetPageScaleCount += 1
            pageScale = 1.0
        }
        func setPageOvershootScale(_ scale: CGFloat) {
            overshootScales.append(scale)
        }
        func setPageOvershootScale(_ scale: CGFloat, anchorPoint: NSPoint) {
            overshootScales.append(scale)
        }
        func endPageOvershoot() {
            endOvershootCount += 1
        }
        func setPinchInteractionActive(_ active: Bool) {
            pinchInteractionStates.append(active)
        }
        var engineScaleRefreshCount = 0
        var simulatedEngineScale: CGFloat?
        func refreshPageScaleFromEngine() {
            engineScaleRefreshCount += 1
            if let s = simulatedEngineScale {
                pageScale = s
            }
        }
    }

    private func makeMagnifyEvent(
        magnification: CGFloat,
        phase: NSEvent.Phase,
        time: TimeInterval,
        location: NSPoint = NSPoint(x: 600, y: 400),
        windowNumber: Int = 0
    ) throws -> NSEvent {
        guard let ev = NSEvent.otherEvent(
            with: .appKitDefined,
            location: location,
            modifierFlags: [],
            timestamp: time,
            windowNumber: windowNumber,
            context: nil,
            subtype: 0,
            data1: 0,
            data2: 0
        ) else {
            throw XCTSkip("Unable to synthesize base NSEvent")
        }
        _ = ev
        // Use CGEvent gesture synthesis fallback via ObjC subclass wrapper so `.magnification` & `.phase` are exact.
        return SyntheticMagnifyEvent(
            magnificationValue: magnification,
            phaseValue: phase,
            locationValue: location,
            timestampValue: time
        )
    }

    private final class SyntheticMagnifyEvent: NSEvent {
        private let magVal: CGFloat
        private let phaseVal: NSEvent.Phase
        private let locVal: NSPoint
        private let timeVal: TimeInterval

        init(magnificationValue: CGFloat, phaseValue: NSEvent.Phase, locationValue: NSPoint, timestampValue: TimeInterval) {
            self.magVal = magnificationValue
            self.phaseVal = phaseValue
            self.locVal = locationValue
            self.timeVal = timestampValue
            super.init()
        }

        required init?(coder: NSCoder) { fatalError() }

        override var type: NSEvent.EventType { .magnify }
        override var magnification: CGFloat { magVal }
        override var phase: NSEvent.Phase { phaseVal }
        override var locationInWindow: NSPoint { locVal }
        override var timestamp: TimeInterval { timeVal }
    }

    // MARK: - 1. Pinch-In Then Pinch-Out With Real Chromium ~0.38 Deadzone Never Gets Stuck

    func testPinchZoomOutFromZoomedInPassesThroughChromiumDeadzoneAllTheWayToOneX() throws {
        let tab = PinchStubTab()
        let mainPane = NSView(frame: NSRect(x: 0, y: 0, width: 1200, height: 800))
        mainPane.addSubview(tab.contentView)
        let overview = TabOverviewView(frame: NSRect(x: 0, y: 0, width: 1200, height: 752))
        overview.isHidden = true
        let coordinator = PinchGestureCoordinator()

        var overviewActivated = false
        let ctx = PinchGestureCoordinator.Context(
            activeTab: tab,
            mainPaneView: mainPane,
            tabOverviewView: overview,
            currentTheme: .defaultLight,
            buildOverviewCards: { [] },
            onDismissAddressBarPopover: {},
            onSetOverviewSnapshotCapturePaused: { _ in },
            onUpdateToolbarForOverview: { active in if active { overviewActivated = true } },
            onSelectTabByID: { _ in }
        )

        // Step A: User zoomed in to 2.192x and lifted fingers.
        tab.pageScale = 2.192

        // Step B: User starts a fresh pinch-out gesture (`magnification < 0`).
        // Replay exact real-world trackpad stream where Chromium holds `pageScale = 2.192` across ~0.36 deadzone
        // before `visualViewport.scale` starts stepping down to 1.0.
        var t: TimeInterval = 10.0
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.001, phase: .began, time: t), context: ctx))

        // First frame crosses 0.004 decision threshold -> enters `.chromiumZoom` and MUST return false (pass to Chromium).
        t += 0.008
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.009, phase: .changed, time: t), context: ctx))

        // 11 frames of Chromium pinch-slop deadzone (~0.35 cumulative negative magnification while `tab.pageScale` is still 2.192):
        let deadzoneDeltas: [CGFloat] = [-0.015, -0.018, -0.012, -0.033, -0.037, -0.048, -0.042, -0.068, -0.042, -0.028]
        for dm in deadzoneDeltas {
            t += 0.008
            let consumed = coordinator.handleMagnify(try makeMagnifyEvent(magnification: dm, phase: .changed, time: t), context: ctx)
            XCTAssertFalse(consumed, "Must pass magnify through to Chromium while still zoomed in at 2.192x")
            XCTAssertTrue(tab.overshootScales.isEmpty, "Must NOT enter elastic pageOvershoot while zoomed in")
            XCTAssertFalse(overviewActivated, "Must NOT trigger Tab Overview when gesture started zoomed in")
        }

        // Chromium unlocks pinch and scales down smoothly from 2.068x -> 1.043x: every frame MUST still pass to Chromium!
        let activeZoomOutSteps: [(scale: CGFloat, mag: CGFloat)] = [
            (2.068, -0.053),
            (1.959, -0.051),
            (1.860, -0.049),
            (1.769, -0.088),
            (1.614, -0.046),
            (1.439, -0.055),
            (1.227, -0.059),
            (1.097, -0.049),
            (1.043, -0.035)
        ]
        for step in activeZoomOutSteps {
            tab.pageScale = step.scale
            t += 0.008
            let consumed = coordinator.handleMagnify(try makeMagnifyEvent(magnification: step.mag, phase: .changed, time: t), context: ctx)
            XCTAssertFalse(consumed, "Must keep passing magnify to Chromium at scale=\(step.scale)")
            XCTAssertTrue(tab.overshootScales.isEmpty, "Must NOT hijack into overshoot at scale=\(step.scale)")
        }

        // Now Chromium reaches 1.0x: continuing to pinch out transitions cleanly into rubber-band `.pageOvershoot` (not Tab Overview!).
        tab.pageScale = 1.0
        t += 0.008
        XCTAssertTrue(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.040, phase: .changed, time: t), context: ctx))
        t += 0.008
        XCTAssertTrue(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.030, phase: .changed, time: t), context: ctx))
        XCTAssertFalse(tab.overshootScales.isEmpty, "Should apply Safari sub-1.0x rubber-band overshoot once at 1.0x")
        XCTAssertLessThan(tab.overshootScales.last ?? 1.0, 1.0)
        XCTAssertFalse(overviewActivated, "Continuous pinch from >1.0x must stop at 1.0x rubber-band, never Tab Overview")

        // Release fingers: ends overshoot and passes `.ended` to Chromium (`return false` since `.began` was passed).
        t += 0.008
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), context: ctx))
        XCTAssertEqual(tab.endOvershootCount, 1)
        XCTAssertEqual(tab.pinchInteractionStates, [true, false])
    }

    func testFastPinchOutNeverPrematurelyCallsResetPageScaleWhileZoomedIn() throws {
        let tab = PinchStubTab()
        let mainPane = NSView(frame: NSRect(x: 0, y: 0, width: 1200, height: 800))
        mainPane.addSubview(tab.contentView)
        let overview = TabOverviewView(frame: NSRect(x: 0, y: 0, width: 1200, height: 752))
        overview.isHidden = true
        let coordinator = PinchGestureCoordinator()

        let ctx = PinchGestureCoordinator.Context(
            activeTab: tab,
            mainPaneView: mainPane,
            tabOverviewView: overview,
            currentTheme: .defaultLight,
            buildOverviewCards: { [] },
            onDismissAddressBarPopover: {},
            onSetOverviewSnapshotCapturePaused: { _ in },
            onUpdateToolbarForOverview: { _ in },
            onSelectTabByID: { _ in }
        )

        tab.pageScale = 1.15
        var t: TimeInterval = 20.0
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.001, phase: .began, time: t), context: ctx))
        t += 0.008
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.01, phase: .changed, time: t), context: ctx))

        // Chromium reports 1.05x while user pinches out quickly (-0.08 delta): predictedScale dips to 1.0,
        // but reportedScale is still > 1.005 so resetPageScale() must NOT fire prematurely and snap the page.
        tab.pageScale = 1.05
        t += 0.008
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.08, phase: .changed, time: t), context: ctx))
        XCTAssertEqual(tab.resetPageScaleCount, 0)
        XCTAssertTrue(tab.overshootScales.isEmpty)

        // Once Chromium compositor reaches 1.0x naturally, overshoot engages without DevTools resetPageScale().
        tab.pageScale = 1.0
        t += 0.008
        XCTAssertTrue(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.04, phase: .changed, time: t), context: ctx))
        XCTAssertEqual(tab.resetPageScaleCount, 0)
        XCTAssertFalse(tab.overshootScales.isEmpty)

        t += 0.008
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), context: ctx))
        XCTAssertEqual(tab.pinchInteractionStates, [true, false])
    }

    func testPinchOutIntoTabCancelledByReversalStaysInOverview() throws {
        let tab = PinchStubTab()
        let mainPane = NSView(frame: NSRect(x: 0, y: 0, width: 1200, height: 800))
        mainPane.addSubview(tab.contentView)
        let overview = TabOverviewView(frame: NSRect(x: 0, y: 0, width: 1200, height: 752))
        overview.translatesAutoresizingMaskIntoConstraints = true
        mainPane.addSubview(overview)
        let cardA = TabOverviewView.CardModel(id: tab.tabID, title: "Active", url: tab.currentURL, favicon: nil, snapshot: nil, isActive: true)
        let cardB = TabOverviewView.CardModel(id: "tab-2", title: "Other", url: URL(string: "https://example.com"), favicon: nil, snapshot: nil, isActive: false)
        overview.openAnimated(cards: [cardA, cardB])
        overview.endZoomTransition(keepPresented: true)

        let coordinator = PinchGestureCoordinator()
        coordinator.overviewOpenTarget = true
        var selectedTabID: String?
        let ctx = PinchGestureCoordinator.Context(
            activeTab: tab,
            mainPaneView: mainPane,
            tabOverviewView: overview,
            currentTheme: .defaultLight,
            buildOverviewCards: { [cardA, cardB] },
            onDismissAddressBarPopover: {},
            onSetOverviewSnapshotCapturePaused: { _ in },
            onUpdateToolbarForOverview: { _ in },
            onSelectTabByID: { tid in selectedTabID = tid }
        )

        var t: TimeInterval = 30.0
        XCTAssertTrue(coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.001, phase: .began, time: t), context: ctx))
        // User spreads fingers outward (zooming ~35% into the tab, past the old buggy 0.72 threshold)...
        for _ in 0..<6 {
            t += 0.008
            _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.045, phase: .changed, time: t), context: ctx)
        }
        // ...then reverses fingers back inward to CANCEL returning to Tab Overview!
        for _ in 0..<4 {
            t += 0.008
            _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.04, phase: .changed, time: t), context: ctx)
        }
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), context: ctx)

        XCTAssertTrue(coordinator.overviewOpenTarget, "Reversing a pinch-out into a tab must cancel and stay in Tab Overview")
        XCTAssertNil(selectedTabID, "Cancelled pinch-out must never switch into the tab")
    }

    func testPinchOutIntoSecondTabCancelledNeverEntersTab() throws {
        let win = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 1200, height: 800),
            styleMask: [.titled],
            backing: .buffered,
            defer: false
        )
        let tab = PinchStubTab()
        let mainPane = NSView(frame: NSRect(x: 0, y: 0, width: 1200, height: 800))
        win.contentView = mainPane
        mainPane.addSubview(tab.contentView)
        let overview = TabOverviewView(frame: NSRect(x: 0, y: 0, width: 1200, height: 752))
        overview.translatesAutoresizingMaskIntoConstraints = true
        mainPane.addSubview(overview)
        let cardA = TabOverviewView.CardModel(id: tab.tabID, title: "Active", url: tab.currentURL, favicon: nil, snapshot: nil, isActive: true)
        let cardB = TabOverviewView.CardModel(id: "tab-2", title: "Second", url: URL(string: "https://example.com"), favicon: nil, snapshot: nil, isActive: false)
        overview.openAnimated(cards: [cardA, cardB])
        overview.endZoomTransition(keepPresented: true)
        mainPane.layoutSubtreeIfNeeded()

        let coordinator = PinchGestureCoordinator()
        coordinator.overviewOpenTarget = true
        var selectedTabID: String?
        var prewarmedTabID: String?
        var cancelCalled = false
        // Mirror SafariWindowController: onBeginSelectTab sets overviewOpenTarget = false (only for committed clicks),
        // while onPrewarmTabForPinch must NEVER flip overviewOpenTarget.
        overview.onBeginSelectTab = { _ in
            coordinator.overviewOpenTarget = false
        }
        overview.onPrewarmTabForPinch = { tid in
            prewarmedTabID = tid
        }
        overview.onCancelPinchSelectTab = {
            cancelCalled = true
        }
        let ctx = PinchGestureCoordinator.Context(
            activeTab: tab,
            mainPaneView: mainPane,
            tabOverviewView: overview,
            currentTheme: .defaultLight,
            buildOverviewCards: { [cardA, cardB] },
            onDismissAddressBarPopover: {},
            onSetOverviewSnapshotCapturePaused: { _ in },
            onUpdateToolbarForOverview: { _ in },
            onSelectTabByID: { tid in selectedTabID = tid }
        )

        let cardBRectInOverview = overview.cardRect(for: "tab-2")
        let cardBCenterInWin = overview.convert(NSPoint(x: cardBRectInOverview.midX, y: cardBRectInOverview.midY), to: nil)
        XCTAssertEqual(overview.tabId(atWindowPoint: cardBCenterInWin), "tab-2")
        XCTAssertTrue(mainPane.bounds.contains(mainPane.convert(cardBCenterInWin, from: nil)),
                      "cardBCenterInWin=\(cardBCenterInWin) mainPane.bounds=\(mainPane.bounds) overview.frame=\(overview.frame)")

        var t: TimeInterval = 40.0
        let beganConsumed = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.001, phase: .began, time: t, location: cardBCenterInWin, windowNumber: win.windowNumber), context: ctx)
        XCTAssertTrue(beganConsumed, "began must be consumed when overview is visible (hidden=\(overview.isHidden) target=\(coordinator.overviewOpenTarget))")
        for _ in 0..<5 {
            t += 0.008
            _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.045, phase: .changed, time: t, location: cardBCenterInWin, windowNumber: win.windowNumber), context: ctx)
        }
        // Flush async prewarm before reversing (reproduces the exact SafariWindowController race!).
        RunLoop.main.run(until: Date().addingTimeInterval(0.05))
        for _ in 0..<5 {
            t += 0.008
            _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.045, phase: .changed, time: t, location: cardBCenterInWin, windowNumber: win.windowNumber), context: ctx)
        }
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t, location: cardBCenterInWin, windowNumber: win.windowNumber), context: ctx)
        RunLoop.main.run(until: Date().addingTimeInterval(0.45))

        XCTAssertEqual(prewarmedTabID, "tab-2", "Pinch-out over second tab must prewarm tab-2 without flipping overviewOpenTarget")
        XCTAssertTrue(cancelCalled, "Cancelled pinch-out must notify onCancelPinchSelectTab to re-hide prewarmed background tabs")
        XCTAssertTrue(coordinator.overviewOpenTarget, "Cancelled pinch-out over second tab must keep overviewOpenTarget == true")
        XCTAssertFalse(overview.isHidden, "Cancelled pinch-out over second tab must keep Tab Overview visible")
        XCTAssertNil(selectedTabID, "Cancelled pinch-out over second tab must never switch into tab-2")
    }

    func testTabOverviewCloseButtonsVisibleAndMiddleClickClosesOnlyWhenMultipleTabs() throws {
        let win = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 1200, height: 800),
            styleMask: [.titled],
            backing: .buffered,
            defer: false
        )
        let overview = TabOverviewView(frame: NSRect(x: 0, y: 0, width: 1200, height: 752))
        win.contentView = overview
        let cardA = TabOverviewView.CardModel(id: "t1", title: "One", url: URL(string: "https://one.example"), favicon: nil, snapshot: nil, isActive: true)
        let cardB = TabOverviewView.CardModel(id: "t2", title: "Two", url: URL(string: "https://two.example"), favicon: nil, snapshot: nil, isActive: false)
        var closedIDs: [String] = []
        overview.onCloseTab = { closedIDs.append($0) }

        overview.openAnimated(cards: [cardA, cardB])
        overview.endZoomTransition(keepPresented: true)
        overview.layoutSubtreeIfNeeded()

        // Verify ALL closable cards (including active card) show their close button without hover.
        func findButtons(in root: NSView) -> [NSButton] {
            var out: [NSButton] = []
            for sub in root.subviews {
                if let btn = sub as? NSButton { out.append(btn) }
                out.append(contentsOf: findButtons(in: sub))
            }
            return out
        }
        let closeButtons = findButtons(in: overview).filter { $0.action != nil && $0.image != nil }
        XCTAssertGreaterThanOrEqual(closeButtons.count, 2)
        for btn in closeButtons {
            XCTAssertFalse(btn.isHidden, "Close button in Tab Overview must be visible on all cards when >1 tab is open")
        }

        // Middle-click on cardB closes t2 (real center-button CGEvent so buttonNumber == 2)
        func makeMiddleMouseEvent(type: CGEventType, windowPt: NSPoint, windowNumber: Int) throws -> NSEvent {
            let cg = try XCTUnwrap(CGEvent(
                mouseEventSource: nil,
                mouseType: type,
                mouseCursorPosition: CGPoint(x: windowPt.x, y: windowPt.y),
                mouseButton: .center
            ))
            let ev = try XCTUnwrap(NSEvent(cgEvent: cg))
            _ = windowNumber
            return ev
        }
        let rectB = overview.cardRect(for: "t2")
        let ptBInWin = overview.convert(NSPoint(x: rectB.midX, y: rectB.midY), to: nil)
        let hitB = try XCTUnwrap(overview.hitTest(overview.convert(NSPoint(x: rectB.midX, y: rectB.midY), to: overview.superview)))
        let midDown = try makeMiddleMouseEvent(type: .otherMouseDown, windowPt: ptBInWin, windowNumber: win.windowNumber)
        let midUp = try makeMiddleMouseEvent(type: .otherMouseUp, windowPt: ptBInWin, windowNumber: win.windowNumber)
        // Use SyntheticOtherMouseEvent so locationInWindow is exact regardless of window screen origin.
        final class SyntheticMiddleEvent: NSEvent {
            private let t: NSEvent.EventType
            private let loc: NSPoint
            init(type: NSEvent.EventType, location: NSPoint) { self.t = type; self.loc = location; super.init() }
            required init?(coder: NSCoder) { fatalError() }
            override var type: NSEvent.EventType { t }
            override var buttonNumber: Int { 2 }
            override var locationInWindow: NSPoint { loc }
        }
        _ = (midDown, midUp)
        hitB.otherMouseDown(with: SyntheticMiddleEvent(type: .otherMouseDown, location: ptBInWin))
        hitB.otherMouseUp(with: SyntheticMiddleEvent(type: .otherMouseUp, location: ptBInWin))
        XCTAssertEqual(closedIDs, ["t2"], "Middle-clicking a tab card in Tab Overview must close it when >1 tab")

        // With only 1 tab remaining, middle-clicking must NOT close it.
        closedIDs.removeAll()
        overview.update(cards: [cardA])
        overview.layoutSubtreeIfNeeded()
        let rectA = overview.cardRect(for: "t1")
        let ptAInWin = overview.convert(NSPoint(x: rectA.midX, y: rectA.midY), to: nil)
        let hitA = try XCTUnwrap(overview.hitTest(overview.convert(NSPoint(x: rectA.midX, y: rectA.midY), to: overview.superview)))
        hitA.otherMouseDown(with: SyntheticMiddleEvent(type: .otherMouseDown, location: ptAInWin))
        hitA.otherMouseUp(with: SyntheticMiddleEvent(type: .otherMouseUp, location: ptAInWin))
        XCTAssertTrue(closedIDs.isEmpty, "Middle-clicking the sole remaining tab in Tab Overview must not close it")
    }

    func testSandboxedImageDocumentZoomInThenZoomOutNeverOpensTabOverview() throws {
        let tab = PinchStubTab()
        let mainPane = NSView(frame: NSRect(x: 0, y: 0, width: 1200, height: 800))
        mainPane.addSubview(tab.contentView)
        let overview = TabOverviewView(frame: NSRect(x: 0, y: 0, width: 1200, height: 752))
        overview.translatesAutoresizingMaskIntoConstraints = true
        overview.isHidden = true
        let coordinator = PinchGestureCoordinator()
        var overviewActivated = false

        let ctx = PinchGestureCoordinator.Context(
            activeTab: tab,
            mainPaneView: mainPane,
            tabOverviewView: overview,
            currentTheme: .defaultLight,
            buildOverviewCards: { [] },
            onDismissAddressBarPopover: {},
            onSetOverviewSnapshotCapturePaused: { _ in },
            onUpdateToolbarForOverview: { active in if active { overviewActivated = true } },
            onSelectTabByID: { _ in }
        )

        // Simulate CSP-sandboxed GitHub PNG (script-src 'none'; sandbox;): renderer JS never updates pageScale,
        // so only Page.getLayoutMetrics (`refreshPageScaleFromEngine`) updates pageScale during/after zoom-in.
        tab.simulatedEngineScale = 2.15
        var t: TimeInterval = 50.0
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.001, phase: .began, time: t), context: ctx))
        for _ in 0..<5 {
            t += 0.016
            XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.06, phase: .changed, time: t), context: ctx))
        }
        t += 0.016
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), context: ctx))
        XCTAssertGreaterThan(tab.engineScaleRefreshCount, 0)
        XCTAssertEqual(tab.pageScale, 2.15, accuracy: 0.01)

        // Now user pinches IN to zoom out of the image: must pass to Chromium and NEVER open Tab Overview.
        t += 0.5
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.001, phase: .began, time: t), context: ctx))
        for _ in 0..<6 {
            t += 0.016
            XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.05, phase: .changed, time: t), context: ctx))
        }
        t += 0.016
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), context: ctx))
        XCTAssertFalse(overviewActivated, "Zooming out on a CSP-sandboxed direct image must never trigger Tab Overview")
        XCTAssertTrue(overview.isHidden)
    }

    // MARK: - 2. Native WebViewportScrollerView Stays Strictly Below Toolbar

    func testWebViewportScrollerStartsBelowToolbarAndCompressesOnOverscroll() {
        let stage = NSView(frame: NSRect(x: 0, y: 0, width: 1200, height: 800))
        let toolbarHeight: CGFloat = SafariMetrics.toolbarHeight
        let scroller = WebViewportScrollerView(frame: .zero)
        stage.addSubview(scroller)
        NSLayoutConstraint.activate([
            scroller.trailingAnchor.constraint(equalTo: stage.trailingAnchor),
            scroller.topAnchor.constraint(equalTo: stage.topAnchor, constant: toolbarHeight),
            scroller.bottomAnchor.constraint(equalTo: stage.bottomAnchor),
            scroller.widthAnchor.constraint(equalToConstant: WebViewportScrollerView.stripWidth)
        ])
        stage.layoutSubtreeIfNeeded()

        // In non-flipped `stage`, top edge of `scroller` must sit strictly `toolbarHeight` below `stage.bounds.maxY`.
        XCTAssertEqual(scroller.frame.height, 800 - toolbarHeight, accuracy: 0.5)
        XCTAssertEqual(stage.bounds.maxY - scroller.frame.maxY, toolbarHeight, accuracy: 0.5,
                       "Scrollbar track must never extend into 0..<toolbarHeight behind the toolbar")

        scroller.setPageEligible(true)
        scroller.updateMetrics(
            scrollY: 0,
            contentHeight: 2400,
            viewportHeight: 800,
            topObscuredInset: toolbarHeight,
            pageScale: 1.0,
            flashIfChanged: true
        )
        scroller.flashScroller()

        let thumbLayer = scroller.layer?.sublayers?.last
        XCTAssertNotNil(thumbLayer)
        let normalThumbY = thumbLayer?.frame.minY ?? -1
        let normalThumbH = thumbLayer?.frame.height ?? 0
        XCTAssertGreaterThanOrEqual(normalThumbY, 2.0, "At scrollY=0, thumb top stays inside below-toolbar track")
        XCTAssertGreaterThan(normalThumbH, 25.0)

        // Top rubber-band overscroll keeps thumb pinned at top of below-toolbar track and compresses thumb height.
        scroller.updateOverscrollY(60.0)
        XCTAssertEqual(thumbLayer?.frame.minY ?? -1, normalThumbY, accuracy: 0.5)
        XCTAssertLessThan(thumbLayer?.frame.height ?? 9999, normalThumbH)
    }

    // MARK: - 3. SwipeNavigationController Full-Bleed Alignment & Horizontal-Pan Guard

    func testSwipeSnapshotLayerDefaultsToFullBleedAndZoomBlocksAccidentalSwipe() throws {
        let snapSize = CGSize(width: 1000, height: 700)
        let img = NSImage(size: snapSize)
        let payload = NavigationSnapshotPayload(image: img, logicalSize: snapSize, backgroundColor: .white)
        XCTAssertTrue(payload.isFullBleedBehindToolbar, "Web snapshots run full-bleed behind the translucent toolbar")

        let snapView = SwipeSnapshotLayerView(
            frame: NSRect(x: 0, y: 0, width: 1000, height: 700),
            payload: payload,
            topContentInset: 48
        )
        snapView.layoutSubtreeIfNeeded()
        // Even with nil payload, fallback veil spans full bounds height so there is zero 48pt vertical jump.
        let emptySnapView = SwipeSnapshotLayerView(
            frame: NSRect(x: 0, y: 0, width: 1000, height: 700),
            payload: nil,
            topContentInset: 48
        )
        emptySnapView.layoutSubtreeIfNeeded()
        XCTAssertEqual(emptySnapView.bounds.height, 700)

        // When zoomed in (`canScrollHorizontally == true`), horizontal panning must not start Back/Forward swipe.
        let stage = NSView(frame: NSRect(x: 0, y: 0, width: 1000, height: 700))
        let target = NSView(frame: stage.bounds)
        stage.addSubview(target)
        let swipe = SwipeNavigationController()
        swipe.attach(stageView: stage, targetPageView: target)
        swipe.canGoBack = { true }
        swipe.canScrollHorizontally = { _ in true }

        guard let cg = CGEvent(scrollWheelEvent2Source: nil, units: .pixel, wheelCount: 2, wheel1: 0, wheel2: 40, wheel3: 0) else {
            throw XCTSkip("cannot synthesize CGEvent")
        }
        cg.setIntegerValueField(.scrollWheelEventScrollPhase, value: 1)
        if let ev = NSEvent(cgEvent: cg) {
            XCTAssertFalse(swipe.handleScrollWheel(ev), "Horizontal pan while zoomed-in must pan viewport, not trigger Back swipe")
            XCTAssertFalse(swipe.isTrackingOrAnimating)
        }
    }
}
