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
        var currentOvershootScale: CGFloat = 1.0
        var endOvershootCount: Int = 0
        var endOvershootVelocities: [CGFloat] = []
        var resetPageScaleCount: Int = 0
        var pinchInteractionStates: [Bool] = []
        var scrolledToYs: [CGFloat] = []
        var executedAllFramesScripts: [String] = []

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
        func executeJavaScriptInAllFrames(_ script: String) { executedAllFramesScripts.append(script) }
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
            currentOvershootScale = scale
            overshootScales.append(scale)
        }
        func setPageOvershootScale(_ scale: CGFloat, anchorPoint: NSPoint) {
            currentOvershootScale = scale
            overshootScales.append(scale)
        }
        func endPageOvershoot() {
            endOvershootCount += 1
            currentOvershootScale = 1.0
        }
        func endPageOvershoot(velocity: CGFloat) {
            endOvershootCount += 1
            endOvershootVelocities.append(velocity)
            currentOvershootScale = 1.0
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

    private final class PinchWidget: NSView {
        var immediateBegins = 0
        var phases: [NSEvent.Phase] = []

        @objc(magnifyWithEvent:isSyntheticallyInjected:)
        func begin(_ event: NSEvent, immediate: Bool) {
            if immediate { immediateBegins += 1 }
            phases.append(event.phase)
        }

        override func magnify(with event: NSEvent) {
            phases.append(event.phase)
        }
    }

    func testImmediatePinchKeepsSendingDeltasUntilActualFloor() throws {
        let tab = PinchStubTab()
        let pane = tab.contentView
        let overview = TabOverviewView(frame: pane.bounds)
        overview.isHidden = true
        let context = PinchGestureCoordinator.Context(
            activeTab: tab, mainPaneView: pane, tabOverviewView: overview,
            currentTheme: .defaultLight, buildOverviewCards: { [] },
            onDismissAddressBarPopover: {}, onSetOverviewSnapshotCapturePaused: { _ in },
            onUpdateToolbarForOverview: { _ in }, onSelectTabByID: { _ in }
        )
        let coordinator = PinchGestureCoordinator()
        let widget = PinchWidget()
        let begin = try makeMagnifyEvent(magnification: 0, phase: .began, time: 1)
        tab.pageScale = 1.25
        XCTAssertFalse(coordinator.handleMagnify(begin, context: context))
        XCTAssertFalse(coordinator.beginNativePinch(on: pane, event: begin))
        XCTAssertTrue(coordinator.beginNativePinch(on: widget, event: begin))
        XCTAssertEqual(widget.immediateBegins, 1)
        for (index, scale) in [1.25, 1.02, 1.005, 1.003, 1.0, 1.0].enumerated() {
            tab.pageScale = scale
            let change = try makeMagnifyEvent(magnification: -0.04, phase: .changed, time: 1.01 + Double(index) * 0.01)
            XCTAssertTrue(coordinator.routeMagnify(change, context: context))
            if index < 4 { XCTAssertTrue(tab.overshootScales.isEmpty) }
            if index == 4 { XCTAssertEqual(tab.overshootScales.count, 1, "No idle tick at the native floor") }
        }
        XCTAssertFalse(tab.overshootScales.isEmpty)
        let end = try makeMagnifyEvent(magnification: 0, phase: .ended, time: 1.07)
        XCTAssertTrue(coordinator.routeMagnify(end, context: context))
        XCTAssertFalse(coordinator.isRoutingNativePinch)
        XCTAssertEqual(widget.phases, [.began, .changed, .changed, .changed, .changed, .changed, .ended])
        XCTAssertEqual(tab.resetPageScaleCount, 0)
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

    func testFullscreenVideoZoomInOutAndRubberBandHoldAcrossMidTouchEnd() throws {
        let tab = PinchStubTab()
        let win = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 1200, height: 800),
            styleMask: [.titled],
            backing: .buffered,
            defer: false
        )
        win.contentView = NSView(frame: NSRect(x: 0, y: 0, width: 1200, height: 800))

        let zoom = FullscreenVideoZoom()
        zoom.attach(to: tab)

        var t: TimeInterval = 50.0
        // 0. Zoom IN (1x -> >1.5x) works cleanly and updates `<video>` directly (never `documentElement`).
        zoom.handleIndirectTouchCount(2)
        XCTAssertTrue(zoom.handle(try makeMagnifyEvent(magnification: 0.12, phase: .began, time: t), in: win))
        for _ in 0..<4 {
            t += 0.008
            XCTAssertTrue(zoom.handle(try makeMagnifyEvent(magnification: 0.12, phase: .changed, time: t), in: win))
        }
        XCTAssertGreaterThan(zoom.scale, 1.5, "Video pinch-to-zoom IN must scale smoothly above 1.0x")
        XCTAssertTrue(tab.executedAllFramesScripts.first?.contains("t.style.setProperty('--sx-s'") == true,
                      "Video zoom must install transform script on video/media container, never documentElement")
        XCTAssertLessThan(tab.executedAllFramesScripts.last?.count ?? 9999, 140,
                          "High-frequency 120Hz pinch ticks must send compact calls instead of reparsing the full script")
        t += 0.008
        XCTAssertTrue(zoom.handle(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), in: win))
        zoom.handleIndirectTouchCount(0)
        XCTAssertGreaterThan(zoom.scale, 1.5, "Releasing fingers after zoom IN must keep zoomed scale")

        // Reset back to 1.0x via pinch out.
        zoom.reset()
        XCTAssertEqual(zoom.scale, 1.0, accuracy: 0.0001)

        // 1. Two fingers touch trackpad and pinch inward below 1.0x -> enters smooth rubber band.
        zoom.handleIndirectTouchCount(2)
        t += 0.05
        XCTAssertTrue(zoom.handle(try makeMagnifyEvent(magnification: -0.05, phase: .began, time: t), in: win))
        for _ in 0..<6 {
            t += 0.008
            XCTAssertTrue(zoom.handle(try makeMagnifyEvent(magnification: -0.07, phase: .changed, time: t), in: win))
        }
        let scaleBeforePrematureEnd = zoom.scale
        XCTAssertLessThan(scaleBeforePrematureEnd, 0.94)
        XCTAssertTrue(zoom.isRubberBanding)

        // 2. macOS ends `.magnify` mid-touch while 2 fingers are still on trackpad -> must NOT snap back!
        t += 0.008
        let scriptsBeforeEnd = tab.executedAllFramesScripts.count
        XCTAssertTrue(zoom.handle(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), in: win))
        XCTAssertEqual(zoom.scale, scaleBeforePrematureEnd, accuracy: 0.0001,
                       "Must hold fullscreen video rubber-band scale while 2 fingers remain on trackpad")
        XCTAssertEqual(tab.executedAllFramesScripts.count, scriptsBeforeEnd,
                       "Must not emit spring-back Z.z(1,...,1) while fingers remain down")

        // 3. Accidental two-finger scroll drift while holding rubber band is swallowed.
        if let cg = CGEvent(scrollWheelEvent2Source: nil, units: .pixel, wheelCount: 2, wheel1: -10, wheel2: 0, wheel3: 0),
           let scrollEv = NSEvent(cgEvent: cg) {
            XCTAssertTrue(zoom.handle(scrollEv, in: win), "Scroll drift during rubber-band hold must be swallowed")
        }

        // 4. Resumed `.magnify` `.began` without lifting fingers continues smoothly downward (no jump toward 1.0).
        t += 0.016
        XCTAssertTrue(zoom.handle(try makeMagnifyEvent(magnification: -0.05, phase: .began, time: t), in: win))
        XCTAssertLessThanOrEqual(zoom.scale, scaleBeforePrematureEnd,
                                 "Resumed pinch during same physical touch must continue smoothly without resetting rawScale")

        // 5. Mid-touch end again, then fingers finally lift (count -> 0) -> triggers animated spring back to 1.0x.
        t += 0.008
        XCTAssertTrue(zoom.handle(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), in: win))
        XCTAssertLessThan(zoom.scale, 1.0)
        zoom.handleIndirectTouchCount(0)
        XCTAssertEqual(zoom.scale, 1.0, accuracy: 0.0001)
        XCTAssertTrue(tab.executedAllFramesScripts.last?.contains(".z(1,") == true)
        XCTAssertTrue(tab.executedAllFramesScripts.last?.contains(",1)") == true)
        let installedScript = tab.executedAllFramesScripts.first ?? ""
        XCTAssertTrue(installedScript.contains("Z.animTo=function"),
                      "Video zoom spring-back must animate via WAAPI/rAF (not CSS transition) so video overlay canvases stay locked")
        XCTAssertTrue(installedScript.contains("will-change:transform"),
                      "Video zoom must promote target with will-change:transform for smooth 120Hz GPU scaling")
        XCTAssertFalse(installedScript.contains("transform .3s"),
                       "Must not use CSS transform transition on <video>, which stalls MutationObserver-tracked overlays after release")

        // 6. Trailing zero-delta `.magnify` `.ended` arriving right after finger lift must NOT cancel the spring.
        let countAfterRelease = tab.executedAllFramesScripts.count
        t += 0.004
        XCTAssertTrue(zoom.handle(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), in: win))
        XCTAssertEqual(tab.executedAllFramesScripts.count, countAfterRelease,
                       "Trailing zero-delta .ended after lift must not overwrite transition with anim=0")

        // 7. Fresh zoom instance without live touch telemetry still snaps back immediately on `.magnify` `.ended`.
        let noTouchZoom = FullscreenVideoZoom()
        noTouchZoom.attach(to: tab)
        t += 0.5
        XCTAssertTrue(noTouchZoom.handle(try makeMagnifyEvent(magnification: -0.08, phase: .began, time: t), in: win))
        XCTAssertLessThan(noTouchZoom.scale, 1.0)
        t += 0.008
        XCTAssertTrue(noTouchZoom.handle(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), in: win))
        XCTAssertEqual(noTouchZoom.scale, 1.0, accuracy: 0.0001)
    }

    func testPageOvershootHoldsAcrossMidTouchMagnifyEndUntilFingersLift() throws {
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

        tab.pageScale = 1.3
        var t: TimeInterval = 80.0
        coordinator.handleIndirectTouchCount(2, activeTab: tab)
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.001, phase: .began, time: t), context: ctx))
        t += 0.008
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.02, phase: .changed, time: t), context: ctx))

        // Reach 1.0x and enter page overshoot rubber band.
        tab.pageScale = 1.0
        t += 0.008
        XCTAssertTrue(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.05, phase: .changed, time: t), context: ctx))
        t += 0.008
        XCTAssertTrue(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.05, phase: .changed, time: t), context: ctx))
        let scaleBeforeMidEnd = try XCTUnwrap(tab.overshootScales.last)
        XCTAssertLessThan(scaleBeforeMidEnd, 0.96)

        // Spurious mid-touch `.magnify` `.ended` while 2 fingers remain on trackpad: must hold rubber band!
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), context: ctx)
        XCTAssertEqual(tab.endOvershootCount, 0, "Page overshoot must stay held while 2 fingers remain down")
        XCTAssertTrue(coordinator.isActive)

        // Resuming pinch without lifting fingers continues cleanly below previous scale.
        t += 0.016
        XCTAssertTrue(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.05, phase: .began, time: t), context: ctx))
        let resumedScale = try XCTUnwrap(tab.overshootScales.last)
        XCTAssertLessThan(resumedScale, scaleBeforeMidEnd)

        // End magnify then lift fingers -> releases immediately.
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), context: ctx)
        XCTAssertEqual(tab.endOvershootCount, 0)
        coordinator.handleIndirectTouchCount(0, activeTab: tab)
        XCTAssertEqual(tab.endOvershootCount, 1)
        XCTAssertFalse(coordinator.isActive)
    }

    func testPrivateAutoLockDelayDefaultsToFiveMinutes() {
        XCTAssertNil(ProcessInfo.processInfo.environment["SAFARIUM_PRIVATE_LOCK_DELAY"])
        XCTAssertEqual(SafariWindowController.privateAutoLockDelay, 300.0, accuracy: 0.001)
    }

    func testHTMLVideoFullscreenTabOverlayClickExitsAndHasSafariLabel() throws {
        let win = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 1000, height: 700),
            styleMask: [.titled],
            backing: .buffered,
            defer: false
        )
        let host = NSView(frame: NSRect(x: 0, y: 0, width: 1000, height: 700))
        win.contentView = host

        let overlay = HTMLVideoFullscreenTabOverlayView(frame: host.bounds)
        overlay.translatesAutoresizingMaskIntoConstraints = true
        overlay.isHidden = false
        host.addSubview(overlay)
        host.layoutSubtreeIfNeeded()

        XCTAssertEqual(overlay.accessibilityLabel(), "Click to Exit Full Screen")
        let backdrop = try XCTUnwrap(overlay.subviews.first)
        XCTAssertTrue(backdrop.layerUsesCoreImageFilters)
        let effectView = try XCTUnwrap(overlay.subviews.compactMap { $0 as? NSVisualEffectView }.first)
        XCTAssertEqual(effectView.blendingMode, .withinWindow)
        XCTAssertEqual(effectView.material, .popover)
        let label = try XCTUnwrap(effectView.subviews.first as? NSTextField)
        XCTAssertEqual(label.stringValue, "Click to Exit Full Screen")

        // Verify live video frame updates populate and clear the blurred backdrop layer cleanly.
        let ctx = try XCTUnwrap(CGContext(
            data: nil, width: 16, height: 9, bitsPerComponent: 8, bytesPerRow: 64,
            space: CGColorSpaceCreateDeviceRGB(),
            bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
        ))
        let frameImg = try XCTUnwrap(ctx.makeImage())
        overlay.updateVideoFrame(frameImg)
        XCTAssertNotNil(backdrop.layer?.contents)
        overlay.clearVideoFrame()
        XCTAssertNil(backdrop.layer?.contents)

        var exitCount = 0
        overlay.onExitRequested = { exitCount += 1 }

        final class SyntheticMouseEvent: NSEvent {
            private let t: NSEvent.EventType
            private let loc: NSPoint
            init(type: NSEvent.EventType, location: NSPoint) { self.t = type; self.loc = location; super.init() }
            required init?(coder: NSCoder) { fatalError() }
            override var type: NSEvent.EventType { t }
            override var locationInWindow: NSPoint { loc }
        }

        // Clicking inside invokes onExitRequested.
        overlay.mouseDown(with: SyntheticMouseEvent(type: .leftMouseDown, location: NSPoint(x: 500, y: 350)))
        overlay.mouseUp(with: SyntheticMouseEvent(type: .leftMouseUp, location: NSPoint(x: 500, y: 350)))
        XCTAssertEqual(exitCount, 1)

        // Dragging outside before mouseUp cancels the click.
        overlay.mouseDown(with: SyntheticMouseEvent(type: .leftMouseDown, location: NSPoint(x: 500, y: 350)))
        overlay.mouseUp(with: SyntheticMouseEvent(type: .leftMouseUp, location: NSPoint(x: -50, y: -50)))
        XCTAssertEqual(exitCount, 1)
    }

    func testPinchZoomOutRubberBandTriggersEvenWhenVisualViewportStallsSlightlyAboveOneX() throws {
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

        // Case 1: Page started with tiny residual zoom (1.015x) where Chromium's 0.38 deadzone never unlocks.
        tab.pageScale = 1.015
        var t: TimeInterval = 100.0
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.001, phase: .began, time: t), context: ctx))
        t += 0.008
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.01, phase: .changed, time: t), context: ctx))
        for _ in 0..<4 {
            t += 0.008
            _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.03, phase: .changed, time: t), context: ctx)
        }
        XCTAssertFalse(tab.overshootScales.isEmpty, "Residual micro-zoom must still trigger page rubber-band overshoot")
        XCTAssertLessThan(tab.overshootScales.last ?? 1.0, 1.0)
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), context: ctx)
        XCTAssertEqual(tab.resetPageScaleCount, 1, "Ending overshoot from residual micro-zoom must reset pageScale cleanly to 1.0")
        XCTAssertEqual(tab.pageScale, 1.0, accuracy: 0.001)

        // Case 2: Fast continuous pinch-in (1.0 -> 1.8x) then pinch-out (1.8 -> 1.0x -> overshoot) while
        // Blink's main-thread `visualViewport.resize` lags 2–3 frames behind Chromium's GPU compositor
        // (draining stale 1.32 -> 1.15 values after GPU already hit 1.00x).
        tab.overshootScales.removeAll()
        tab.pageScale = 1.0
        t += 0.5
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .began, time: t), context: ctx))
        t += 0.008
        XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.02, phase: .changed, time: t), context: ctx))
        // Zoom IN to 1.8x (deadzone unlocks)
        for (sc, dm) in [(CGFloat(1.2), CGFloat(0.18)), (1.5, 0.22), (1.8, 0.18)] {
            tab.pageScale = sc
            t += 0.016
            XCTAssertFalse(coordinator.handleMagnify(try makeMagnifyEvent(magnification: dm, phase: .changed, time: t), context: ctx))
        }
        // Fast zoom OUT: GPU compositor reaches 1.0x after ~-0.59, while Blink telemetry lags behind at 1.48 -> 1.24 -> 1.12.
        for (laggedScale, dm) in [(CGFloat(1.75), CGFloat(-0.15)), (1.48, -0.18), (1.24, -0.18), (1.12, -0.15)] {
            tab.pageScale = laggedScale
            t += 0.012
            _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: dm, phase: .changed, time: t), context: ctx)
        }
        // User keeps pinching inward past 1.0x while telemetry is still lagging at 1.12 -> MUST rubber-band immediately!
        t += 0.012
        let enteredOvershoot = coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.06, phase: .changed, time: t), context: ctx)
        XCTAssertTrue(enteredOvershoot, "Fast pinch-in-then-out must engage rubber-band immediately when GPU reaches 1.0x despite lagged visualViewport telemetry")
        XCTAssertFalse(tab.overshootScales.isEmpty)
        XCTAssertLessThan(tab.overshootScales.last ?? 1.0, 1.0)
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), context: ctx)
        XCTAssertEqual(tab.pageScale, 1.0, accuracy: 0.001)
    }

    func testRubberBandAndInverseRoundTripIsExact() {
        let d = PinchGestureCoordinator.overshootDimension
        for overflow in [CGFloat(0.01), 0.05, 0.15, 0.4, 1.0, 2.5] {
            let offset = PinchGestureCoordinator.rubberBand(overflow, dimension: d)
            let recovered = PinchGestureCoordinator.inverseRubberBand(offset, dimension: d)
            XCTAssertEqual(recovered, overflow, accuracy: 0.0001)
            let scale = PinchGestureCoordinator.overshootScale(forAccum: -overflow)
            XCTAssertEqual(scale, 1.0 - offset, accuracy: 0.0001)
        }
    }

    func testMidFlightOvershootSpringCatchHasZeroJumpAndNeverOpensTabOverview() throws {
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

        // Simulate a spring mid-flight returning from 0.85 -> 1.0, currently at 0.92.
        tab.pageScale = 1.0
        tab.currentOvershootScale = 0.92

        var t: TimeInterval = 200.0
        // User puts 2 fingers back down mid-spring: catches at exact 0.92 without jumping or opening Tab Overview!
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .began, time: t), context: ctx)
        XCTAssertEqual(tab.overshootScales.last ?? 0, 0.92, accuracy: 0.0001)
        XCTAssertFalse(overviewActivated, "Catching an active overshoot spring must never launch Tab Overview")

        // Pinching inward continues smoothly strictly below 0.92 (no jump back to 1.0!).
        t += 0.008
        let consumed = coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.05, phase: .changed, time: t), context: ctx)
        XCTAssertTrue(consumed)
        let nextScale = try XCTUnwrap(tab.overshootScales.last)
        XCTAssertLessThan(nextScale, 0.92)
        XCTAssertGreaterThan(nextScale, 0.85)
        XCTAssertFalse(overviewActivated)
    }

    func testReversingOutOfOvershootResetsExactOneXWithoutFrozenDeadbandAndHandsOffCleanly() throws {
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

        // Enter overshoot from zoomed-in state.
        tab.pageScale = 1.05
        var t: TimeInterval = 300.0
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .began, time: t), context: ctx)
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.03, phase: .changed, time: t), context: ctx)
        tab.pageScale = 1.0
        t += 0.008
        XCTAssertTrue(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.06, phase: .changed, time: t), context: ctx))
        XCTAssertLessThan(tab.currentOvershootScale, 0.98)

        // Reverse outward right into the 0...0.008 hysteresis band: visual scale MUST reach exact 1.0 (never freeze below 1.0!).
        t += 0.008
        XCTAssertTrue(coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.063, phase: .changed, time: t), context: ctx))
        XCTAssertEqual(tab.currentOvershootScale, 1.0, accuracy: 0.0001)

        // Continue outward past hysteresis: hands cleanly back to Chromium zoom (returns false!).
        t += 0.008
        let handedBack = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.04, phase: .changed, time: t), context: ctx)
        XCTAssertFalse(handedBack, "Reversing outward past 1.0x must hand back to Chromium zoom immediately")
        XCTAssertEqual(tab.currentOvershootScale, 1.0, accuracy: 0.0001)

        // Tiny trackpad micro-jitter (-0.003) right after crossing into zoom-in must NOT thrash back into overshoot.
        t += 0.008
        let jitterConsumed = coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.003, phase: .changed, time: t), context: ctx)
        XCTAssertFalse(jitterConsumed, "Micro-jitter immediately after crossing above 1.0x must not thrash back into overshoot")
    }

    func testStationaryTwoFingerHoldOverTwoSecondsDoesNotSnapOvershootBack() throws {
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

        tab.pageScale = 1.2
        var t: TimeInterval = 400.0
        coordinator.handleIndirectTouchCount(2, activeTab: tab)
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .began, time: t), context: ctx)
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.02, phase: .changed, time: t), context: ctx)
        tab.pageScale = 1.0
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.10, phase: .changed, time: t), context: ctx)
        let heldScale = try XCTUnwrap(tab.overshootScales.last)
        XCTAssertLessThan(heldScale, 0.96)

        // User holds 2 fingers completely motionless for 2.5s; macOS sends `.ended` with no new touch events.
        t += 2.5
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), context: ctx)
        XCTAssertEqual(tab.endOvershootCount, 0, "Stationary 2-finger hold >2s must NOT expire and snap back")
        XCTAssertTrue(coordinator.isWaitingForPhysicalRelease)

        // Resuming pinch after another 1.5s without lifting fingers continues smoothly from heldScale.
        t += 1.5
        XCTAssertTrue(coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.06, phase: .began, time: t), context: ctx))
        XCTAssertLessThan(tab.currentOvershootScale, heldScale)

        // Lifting fingers releases immediately.
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), context: ctx)
        coordinator.handleIndirectTouchCount(0, activeTab: tab)
        XCTAssertEqual(tab.endOvershootCount, 1)
        XCTAssertFalse(coordinator.isActive)
    }

    func testOvershootReleasePreservesOutwardVelocityAndDropsStalePausedVelocity() throws {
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

        // 1. Active outward flick release -> positive outward velocity passed to spring.
        tab.pageScale = 1.2
        var t: TimeInterval = 500.0
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .began, time: t), context: ctx)
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.02, phase: .changed, time: t), context: ctx)
        tab.pageScale = 1.0
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.20, phase: .changed, time: t), context: ctx)
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.08, phase: .changed, time: t), context: ctx)
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), context: ctx)
        XCTAssertGreaterThan(try XCTUnwrap(tab.endOvershootVelocities.last), 0.1)

        // 2. Paused >60ms before release -> stale velocity dropped to 0.
        tab.pageScale = 1.2
        t += 0.5
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .began, time: t), context: ctx)
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.02, phase: .changed, time: t), context: ctx)
        tab.pageScale = 1.0
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: -0.20, phase: .changed, time: t), context: ctx)
        t += 0.100 // paused >50ms
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .ended, time: t), context: ctx)
        XCTAssertEqual(try XCTUnwrap(tab.endOvershootVelocities.last), 0.0, accuracy: 0.0001)
    }

    func testHighZoomWiggleNeverPrematurelyTriggersOvershoot() throws {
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

        tab.pageScale = 1.0
        var t: TimeInterval = 600.0
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.0, phase: .began, time: t), context: ctx)
        t += 0.008
        _ = coordinator.handleMagnify(try makeMagnifyEvent(magnification: 0.02, phase: .changed, time: t), context: ctx)
        // Zoom in to 3.5x and wiggle back and forth around 1.45x (still clearly zoomed in).
        for (sc, dm) in [(CGFloat(1.8), CGFloat(0.6)), (2.8, 0.55), (3.5, 0.35), (2.4, -0.30), (1.7, -0.28), (1.45, -0.14), (1.52, 0.06), (1.44, -0.06)] {
            tab.pageScale = sc
            t += 0.016
            let consumed = coordinator.handleMagnify(try makeMagnifyEvent(magnification: dm, phase: .changed, time: t), context: ctx)
            XCTAssertFalse(consumed, "Must never engage overshoot while genuinely zoomed in at \(sc)x")
            XCTAssertTrue(tab.overshootScales.isEmpty)
        }
    }
}
