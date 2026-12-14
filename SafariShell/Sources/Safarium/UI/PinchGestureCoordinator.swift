import AppKit
import QuartzCore

/// Coordinates native 120Hz macOS trackpad pinch gestures across:
/// 1. Chromium GPU compositor visual-viewport zoom (`RenderWidgetHostViewCocoa`)
/// 2. Cursor-anchored 120Hz Core Animation rubber-band overshoot at `1.0x` (Safari-style,
///    interruptible mid-spring, velocity-preserving release, never flying straight into
///    Tab Overview on the same continuous pinch that started zoomed in)
/// 3. Interactive GPU-camera Tab Overview open/close with release velocity handoff
/// 4. Web-app custom pinch zoom (Google Maps, Figma, Excalidraw, PDF viewers via `pageConsumesPinchZoom`)
final class PinchGestureCoordinator {
    struct Context {
        let activeTab: BrowserTabEngine
        let mainPaneView: NSView
        let tabOverviewView: TabOverviewView
        let currentTheme: AdaptiveChromeTheme
        let buildOverviewCards: () -> [TabOverviewView.CardModel]
        let onDismissAddressBarPopover: () -> Void
        let onSetOverviewSnapshotCapturePaused: (Bool) -> Void
        let onUpdateToolbarForOverview: (Bool) -> Void
        let onSelectTabByID: (String) -> Void
    }

    private enum Mode {
        case idle
        case undecided
        case chromiumZoom
        case pageOvershoot
        case swallow
        case openingOverview
        case closingOverview
    }

    /// Tracks Chromium's live GPU compositor `pageScale` across its initial ~0.35–0.40 pinch slop
    /// deadzone and Blink's ~16–50ms `visualViewport.resize` telemetry latency without long-gesture drift.
    private struct CompositorScaleTracker {
        private struct DeltaSample {
            let time: TimeInterval
            let factor: CGFloat
        }

        var startScale: CGFloat = 1.0
        var lastReportedScale: CGFloat = 1.0
        var estimatedScale: CGFloat = 1.0
        var hasUnlocked: Bool = false
        var cumulativePassThroughMag: CGFloat = 0.0
        private var lastDirection: Int = 0
        private var recentDeltas: [DeltaSample] = []

        mutating func reset() {
            startScale = 1.0
            lastReportedScale = 1.0
            estimatedScale = 1.0
            hasUnlocked = false
            cumulativePassThroughMag = 0.0
            lastDirection = 0
            recentDeltas.removeAll(keepingCapacity: true)
        }

        mutating func begin(currentScale: CGFloat) {
            let s = max(1.0, currentScale)
            startScale = s
            lastReportedScale = s
            estimatedScale = s
            hasUnlocked = false
            cumulativePassThroughMag = 0.0
            lastDirection = 0
            recentDeltas.removeAll(keepingCapacity: true)
        }

        mutating func resumeFromOvershoot(initialPositiveMag: CGFloat, time: TimeInterval) {
            let posMag = max(0.0, initialPositiveMag)
            let f = max(1.0, min(2.0, 1.0 + posMag))
            startScale = 1.0
            lastReportedScale = 1.0
            hasUnlocked = true
            cumulativePassThroughMag = posMag
            lastDirection = posMag > 0 ? 1 : 0
            recentDeltas.removeAll(keepingCapacity: true)
            estimatedScale = min(5.0, f)
            if posMag > 0 {
                recentDeltas.append(DeltaSample(time: time, factor: f))
            }
        }

        /// Evaluates a `.changed` magnify tick while in `.chromiumZoom`.
        /// Returns `true` ONLY when Chromium's GPU compositor is already at `1.0x` and this inward
        /// tick should be captured into `.pageOvershoot`.
        mutating func evaluateInwardCrossing(
            magnification mag: CGFloat,
            reportedScale rawReported: CGFloat,
            time: TimeInterval
        ) -> Bool {
            let reported = max(1.0, rawReported)
            let factor = max(0.5, min(2.0, 1.0 + mag))
            let prevEstimated = estimatedScale
            cumulativePassThroughMag += mag

            let dir = mag < -0.0001 ? -1 : (mag > 0.0001 ? 1 : 0)
            if dir != 0 && dir != lastDirection {
                recentDeltas.removeAll(keepingCapacity: true)
                lastDirection = dir
            }

            let cutoff = time - PinchGestureCoordinator.telemetryLatencyWindow
            recentDeltas.removeAll { $0.time < cutoff }

            let reportedChanged = abs(reported - lastReportedScale) > 0.0005
            if reportedChanged {
                let firstUnlock = !hasUnlocked
                lastReportedScale = reported
                hasUnlocked = true
                if firstUnlock {
                    // Deadzone just unlocked: anchor directly to Blink's first changed scale.
                    estimatedScale = reported
                    recentDeltas.removeAll(keepingCapacity: true)
                    recentDeltas.append(DeltaSample(time: time, factor: factor))
                } else {
                    recentDeltas.append(DeltaSample(time: time, factor: factor))
                    let recentFactor = recentDeltas.reduce(CGFloat(1.0)) { $0 * $1.factor }
                    let advanced = max(1.0, min(5.0, estimatedScale * factor))
                    if mag < 0 {
                        // Zooming out: true GPU scale lies in [max(1, reported * recentFactor), reported].
                        let lowerBound = max(1.0, reported * min(1.0, recentFactor))
                        estimatedScale = max(lowerBound, min(reported, advanced))
                    } else if mag > 0 {
                        // Zooming in: true GPU scale lies in [reported, min(5, reported * recentFactor)].
                        let upperBound = min(5.0, reported * max(1.0, recentFactor))
                        estimatedScale = min(upperBound, max(reported, advanced))
                    } else {
                        estimatedScale = reported
                    }
                }
            } else if hasUnlocked {
                recentDeltas.append(DeltaSample(time: time, factor: factor))
                estimatedScale = max(1.0, min(5.0, estimatedScale * factor))
            } else {
                // Still inside Chromium's initial ~0.35–0.40 pinch slop deadzone.
                estimatedScale = reported
            }

            guard mag < 0 else { return false }

            // 1. Standard path: Blink telemetry confirms Chromium is at 1.0x and live GPU estimate agrees
            //    (prevents thrashing back into overshoot on micro-jitter right after reversing outward past 1.0x
            //    while Blink's visualViewport report is still 1 frame behind).
            if reported <= 1.005 && estimatedScale <= 1.002 {
                return true
            }

            // 2. Zero-lag GPU crossing: deadzone is unlocked, the PREVIOUS tick already drove Chromium's
            //    GPU compositor to 1.000x (`prevEstimated <= 1.001`), and Blink's main-thread telemetry
            //    is within the plausible 1–3 frame lag band (`reported <= 1.35`). Letting the exact
            //    crossing tick pass to Chromium guarantees the GPU compositor lands at exact 1.000x
            //    before overshoot starts on the very next 8ms tick.
            if hasUnlocked && prevEstimated <= 1.001 && estimatedScale <= 1.001 && reported <= 1.35 {
                return true
            }

            // 3. Residual micro-zoom recovery: started at 1.002...1.04 where Chromium's ~0.38 deadzone
            //    may never unlock on a modest inward pinch; engage overshoot past -0.08 and reset cleanly on end.
            if !hasUnlocked && startScale <= 1.04 && reported <= 1.04 && cumulativePassThroughMag <= -0.08 {
                return true
            }

            return false
        }
    }

    static let debugPinch = ProcessInfo.processInfo.environment["SAFARIUM_DEBUG_PINCH"] == "1"

    /// Maximum asymptotic sub-1.0x rubber-band shrinkage (`1.0 - 0.22 = 0.78x` asymptote).
    static let overshootDimension: CGFloat = 0.22
    /// Apple UIScrollView / WebKit rubber-band resistance constant (`c = 0.55`).
    static let rubberBandConstant: CGFloat = 0.55
    /// Hard safety floor for extreme synthetic magnification bursts.
    static let minOvershootScale: CGFloat = 0.72
    /// Small positive hysteresis band at `1.0x` when reversing outward from overshoot to prevent boundary jitter.
    private static let overshootExitHysteresis: CGFloat = 0.008
    /// Blink main-thread `visualViewport.resize` latency window used to bound GPU compositor scale estimates.
    private static let telemetryLatencyWindow: TimeInterval = 0.050

    private var mode: Mode = .idle
    private weak var pinchWidget: NSView?
    var isRoutingNativePinch: Bool { pinchWidget != nil }

    // Keep the runtime dependency optional when swapping CEF frameworks.
    func beginNativePinch(on widget: NSView, event: NSEvent) -> Bool {
        let selector = NSSelectorFromString("magnifyWithEvent:isSyntheticallyInjected:")
        guard widget.responds(to: selector), let imp = widget.method(for: selector) else { return false }
        typealias Begin = @convention(c) (NSView, Selector, NSEvent, Bool) -> Void
        pinchWidget = widget
        unsafeBitCast(imp, to: Begin.self)(widget, selector, event, true)
        return true
    }

    // Chromium 158 ignores scale updates until the gesture exceeds 1.5x or
    // drops below 0.667x. Its two-argument entry point skips that threshold
    // on begin. Keep the original event, anchor and native wheel dispatch.
    // Older frameworks and page-owned gestures retain normal AppKit routing.
    func routeMagnify(_ event: NSEvent, context: Context) -> Bool {
        let began = event.phase.contains(.began)
        let ended = !event.phase.intersection([.ended, .cancelled]).isEmpty
        if began { pinchWidget = nil }
        defer { if ended { pinchWidget = nil } }
        if handleMagnify(event, context: context) { return true }
        let tab = context.activeTab
        if began {
            guard mode != .idle, !tab.isNativeInternalPage, !tab.pageConsumesPinchZoom,
                  let root = event.window?.contentView, let parent = root.superview,
                  let widget = root.hitTest(parent.convert(event.locationInWindow, from: nil)),
                  widget.isDescendant(of: tab.contentView),
                  let cls = NSClassFromString("RenderWidgetHostViewCocoa"), widget.isKind(of: cls)
            else { return false }
            return beginNativePinch(on: widget, event: event)
        }
        guard let widget = pinchWidget, widget.window === event.window else { return false }
        widget.magnify(with: event)
        return true
    }

    private var beganPassedToChromium: Bool = false
    /// Latched on `.began` so a continuous pinch-out that started zoomed in (> 1.0x) stops at 1.0x
    /// with rubber-band overshoot instead of accidentally launching Tab Overview.
    private var startedAtBaseScale: Bool = true
    private var scaleTracker = CompositorScaleTracker()

    private var pinchAccum: CGFloat = 0.0
    private var pinchProgress: CGFloat = 1.0
    private var pinchVelocity: CGFloat = 0.0
    private var pinchLastTime: TimeInterval = 0.0
    private var pinchTabID: String?

    private var overshootAccum: CGFloat = 0.0
    private var overshootScaleCurrent: CGFloat = 1.0
    private var overshootVelocity: CGFloat = 0.0
    private var overshootLastTime: TimeInterval = 0.0
    private var overshootAnchorInWindow: NSPoint = .zero
    private var needsResetPageScaleOnEnd: Bool = false

    private var hasLiveTouchEvents: Bool = false
    private var touchingFingerCount: Int = 0
    private var pendingOvershootEndOnPhysicalRelease: Bool = false

    private var pinchEndGeneration = 0
    private var lastEngineScaleRefreshTime: TimeInterval = 0

    /// Reflects whether Tab Overview is currently targeted open (used by both pinch and button toggles).
    var overviewOpenTarget: Bool = false

    var isActive: Bool {
        mode != .idle
    }

    /// True while page overshoot is visually held after a mid-touch `.magnify` `.ended` waiting for fingers to lift.
    var isWaitingForPhysicalRelease: Bool {
        mode == .pageOvershoot && pendingOvershootEndOnPhysicalRelease
    }

    func reset() {
        pinchWidget = nil
        mode = .idle
        beganPassedToChromium = false
        startedAtBaseScale = true
        scaleTracker.reset()
        pinchAccum = 0.0
        pinchProgress = 1.0
        pinchVelocity = 0.0
        pinchLastTime = 0.0
        pinchTabID = nil
        overshootAccum = 0.0
        overshootScaleCurrent = 1.0
        overshootVelocity = 0.0
        overshootLastTime = 0.0
        needsResetPageScaleOnEnd = false
        touchingFingerCount = 0
        pendingOvershootEndOnPhysicalRelease = false
    }

    /// Updates live indirect trackpad finger count (`NSTouch`) so a premature `.magnify` `.ended`/`.cancelled`
    /// while 2+ fingers are still touching the trackpad never snaps page rubber-band back to 1.0x.
    func handleTouchEvent(_ event: NSEvent, activeTab: BrowserTabEngine?) {
        guard event.type == .gesture else { return }
        handleIndirectTouchCount(event.touches(matching: .touching, in: nil).count, activeTab: activeTab)
    }

    func handleIndirectTouchCount(_ count: Int, activeTab: BrowserTabEngine?) {
        hasLiveTouchEvents = true
        touchingFingerCount = max(0, count)
        if touchingFingerCount < 2 && mode == .pageOvershoot && pendingOvershootEndOnPhysicalRelease {
            pendingOvershootEndOnPhysicalRelease = false
            mode = .idle
            if let tab = activeTab {
                finishPageOvershoot(tab: tab, velocity: 0.0)
                tab.setPinchInteractionActive(false)
            } else {
                needsResetPageScaleOnEnd = false
            }
        }
    }

    func endPhysicalGestureIfNeeded(activeTab: BrowserTabEngine?) {
        touchingFingerCount = 0
        guard mode == .pageOvershoot else {
            pendingOvershootEndOnPhysicalRelease = false
            return
        }
        pendingOvershootEndOnPhysicalRelease = false
        mode = .idle
        if let tab = activeTab {
            finishPageOvershoot(tab: tab, velocity: 0.0)
            tab.setPinchInteractionActive(false)
        } else {
            needsResetPageScaleOnEnd = false
        }
    }

    private func finishPageOvershoot(tab: BrowserTabEngine, velocity: CGFloat) {
        tab.endPageOvershoot(velocity: velocity)
        overshootScaleCurrent = 1.0
        overshootVelocity = 0.0
        if needsResetPageScaleOnEnd {
            needsResetPageScaleOnEnd = false
            if tab.pageScale > 1.001 {
                tab.resetPageScale()
            }
        }
    }

    private func applyOvershootTick(deltaMag: CGFloat, timestamp: TimeInterval, tab: BrowserTabEngine) {
        overshootAccum += deltaMag
        let nextScale = Self.overshootScale(forAccum: overshootAccum)
        let rawDt = timestamp - overshootLastTime
        if rawDt >= 0.002 {
            let instVel = (nextScale - overshootScaleCurrent) / CGFloat(rawDt)
            if (instVel > 0 && overshootVelocity < 0) || (instVel < 0 && overshootVelocity > 0) {
                overshootVelocity = instVel
            } else {
                overshootVelocity = overshootVelocity * 0.45 + instVel * 0.55
            }
        }
        overshootLastTime = timestamp
        overshootScaleCurrent = nextScale
        let anchorInTab = tab.contentView.convert(overshootAnchorInWindow, from: nil)
        tab.setPageOvershootScale(nextScale, anchorPoint: anchorInTab)
    }

    /// Processes an AppKit `.magnify` event. Returns `true` when consumed (Chromium must not see it).
    func handleMagnify(_ e: NSEvent, context: Context) -> Bool {
        let tab = context.activeTab
        let overview = context.tabOverviewView
        let ptInMain = context.mainPaneView.convert(e.locationInWindow, from: nil)
        guard context.mainPaneView.bounds.contains(ptInMain) || mode != .idle else { return false }

        if Self.debugPinch {
            fputs("[pinch] phase=\(e.phase.rawValue) mag=\(e.magnification) mode=\(mode) hidden=\(overview.isHidden) target=\(overviewOpenTarget) trans=\(overview.isTransitioning) scale=\(tab.pageScale) est=\(scaleTracker.estimatedScale) ov=\(tab.currentOvershootScale) appPinch=\(tab.pageConsumesPinchZoom)\n", stderr)
        }

        let began = e.phase.contains(.began) || e.phase.contains(.mayBegin)
        let ended = e.phase.contains(.ended) || e.phase.contains(.cancelled)
        let twoFingersHeld = hasLiveTouchEvents && touchingFingerCount >= 2

        if began {
            // Case 1: macOS sent a spurious `.ended` and restarted `.magnify` while 2+ physical fingers
            // remained on the trackpad (even after holding motionless for >1s). Continue seamlessly without
            // resetting `overshootAccum` or snapping back to 1.0x.
            if mode == .pageOvershoot && pendingOvershootEndOnPhysicalRelease && twoFingersHeld {
                pendingOvershootEndOnPhysicalRelease = false
                beganPassedToChromium = false
                overshootLastTime = e.timestamp
                overshootVelocity = 0.0
                if e.phase.contains(.began) && abs(e.magnification) > 0.0001 {
                    if overshootAccum + e.magnification > Self.overshootExitHysteresis {
                        // Immediate outward reversal right on resumed `.began`: clear overshoot and pass `.began` to Chromium.
                        let excess = (overshootAccum + e.magnification) - Self.overshootExitHysteresis
                        tab.setPageOvershootScale(1.0)
                        overshootAccum = 0.0
                        overshootScaleCurrent = 1.0
                        needsResetPageScaleOnEnd = false
                        scaleTracker.resumeFromOvershoot(initialPositiveMag: excess, time: e.timestamp)
                        mode = .chromiumZoom
                        beganPassedToChromium = overview.isHidden
                        return !beganPassedToChromium
                    }
                    applyOvershootTick(deltaMag: e.magnification, timestamp: e.timestamp, tab: tab)
                }
                return true
            }

            if mode == .pageOvershoot {
                finishPageOvershoot(tab: tab, velocity: 0.0)
            }

            pinchEndGeneration += 1
            let activeOvershoot = tab.isNativeInternalPage ? 1.0 : tab.currentOvershootScale

            // Case 2: User placed fingers back down while an overshoot spring-back is still in flight.
            // Catch the spring at its exact live scale (zero jump!) and NEVER launch Tab Overview.
            if activeOvershoot < 0.999 && overview.isHidden && !tab.isNativeInternalPage && !tab.pageConsumesPinchZoom {
                tab.setPinchInteractionActive(true)
                mode = .pageOvershoot
                startedAtBaseScale = false
                scaleTracker.begin(currentScale: 1.0)
                overshootAccum = -Self.inverseRubberBand(1.0 - activeOvershoot, dimension: Self.overshootDimension)
                overshootScaleCurrent = activeOvershoot
                overshootVelocity = 0.0
                overshootLastTime = e.timestamp
                overshootAnchorInWindow = e.locationInWindow
                needsResetPageScaleOnEnd = false
                pendingOvershootEndOnPhysicalRelease = false

                let anchorInTab = tab.contentView.convert(overshootAnchorInWindow, from: nil)
                tab.setPageOvershootScale(activeOvershoot, anchorPoint: anchorInTab)
                if e.phase.contains(.began) && abs(e.magnification) > 0.0001 {
                    applyOvershootTick(deltaMag: e.magnification, timestamp: e.timestamp, tab: tab)
                }
                // Prime Chromium on zero/negative `.began` so reversing outward past 1.0x zooms seamlessly.
                beganPassedToChromium = (e.magnification <= 0.0001)
                return !beganPassedToChromium
            }

            // Case 3: Fresh pinch gesture from idle.
            let currentScale = tab.isNativeInternalPage ? 1.0 : max(1.0, tab.pageScale)
            tab.setPinchInteractionActive(true)
            mode = .undecided
            startedAtBaseScale = (currentScale <= 1.001)
            scaleTracker.begin(currentScale: currentScale)
            pinchAccum = 0.0
            pinchProgress = 1.0
            pinchVelocity = 0.0
            pinchLastTime = e.timestamp
            overshootAccum = 0.0
            overshootScaleCurrent = 1.0
            overshootVelocity = 0.0
            overshootLastTime = e.timestamp
            overshootAnchorInWindow = e.locationInWindow
            needsResetPageScaleOnEnd = false
            pendingOvershootEndOnPhysicalRelease = false
            if e.phase.contains(.began) && abs(e.magnification) > 0.0001 {
                pinchAccum = e.magnification
            }

            // Chromium's RenderWidgetHostViewCocoa ignores `.changed` magnify events unless it saw `.began`.
            // Pass `.began` through whenever Tab Overview is hidden; if we later claim the gesture for
            // Tab Overview or overshoot, we hold `.changed` and pass `.ended` so Chromium closes cleanly.
            beganPassedToChromium = overview.isHidden
            return !beganPassedToChromium
        }

        if mode == .idle {
            if ended { tab.setPinchInteractionActive(false) }
            return false
        }

        if ended {
            if mode == .openingOverview || mode == .closingOverview {
                // Ending the pinch lets the page sample its top-edge color (a GPU readback) ~30 ms later, which
                // dropped frames of the zoom that is about to run: signal it once the zoom has landed.
                pinchEndGeneration += 1
                let gen = pinchEndGeneration
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.45) { [weak self] in
                    guard let self, self.pinchEndGeneration == gen else { return }
                    tab.setPinchInteractionActive(false)
                }
            } else if !(mode == .pageOvershoot && twoFingersHeld) {
                tab.setPinchInteractionActive(false)
            }
        }

        pinchAccum += e.magnification

        if mode == .undecided {
            if ended {
                mode = .idle
                return !beganPassedToChromium
            }
            if abs(pinchAccum) < 0.004 { return true }

            let overviewShown = !overview.isHidden && overviewOpenTarget
            let pageHandlesPinch = !tab.isNativeInternalPage && tab.pageConsumesPinchZoom

            if overviewShown {
                if pinchAccum > 0 {
                    if overview.isTransitioning {
                        overview.interruptSpringForInteractivePinch()
                    } else {
                        pinchTabID = overview.tabId(atWindowPoint: e.locationInWindow) ?? tab.tabID
                        overview.apply(theme: context.currentTheme)
                        if !overview.beginExitZoomFromCurrentGrid(tabId: pinchTabID) {
                            overview.beginZoomTransition(
                                cards: context.buildOverviewCards(),
                                tabId: pinchTabID,
                                progress: 1.0
                            )
                        }
                        if let targetID = pinchTabID, targetID != tab.tabID, let prewarm = overview.onPrewarmTabForPinch {
                            DispatchQueue.main.async {
                                prewarm(targetID)
                            }
                        }
                    }
                    mode = .closingOverview
                    let pageW = max(1, overview.fullPageRect.width)
                    let curRatio = max(0.1, overview.zoomRect.width / pageW)
                    let cardRatio = max(0.1, overview.cardRect(for: pinchTabID).width / pageW)
                    pinchProgress = curRatio
                    pinchAccum = log(max(0.1, curRatio / cardRatio)) / 2.25
                } else {
                    mode = .swallow
                }
            } else if pinchAccum < 0
                        && startedAtBaseScale
                        && !pageHandlesPinch
                        && (overview.isHidden || overview.isTransitioning) {
                context.onDismissAddressBarPopover()
                if overview.isTransitioning {
                    overview.interruptSpringForInteractivePinch()
                } else {
                    pinchTabID = tab.tabID
                    overviewOpenTarget = true
                    context.onSetOverviewSnapshotCapturePaused(true)
                    overview.apply(theme: context.currentTheme)
                    overview.beginZoomTransition(
                        cards: context.buildOverviewCards(),
                        tabId: pinchTabID,
                        progress: 0.0
                    )
                }
                mode = .openingOverview
                let pageW = max(1, overview.fullPageRect.width)
                let curRatio = max(0.1, min(1.05, overview.zoomRect.width / pageW))
                pinchProgress = curRatio
                pinchAccum = log(max(0.1, curRatio)) / 2.25
            } else {
                // Native 120Hz Chromium compositor zoom (or web-app custom pinch zoom on maps/canvas/PDF).
                mode = .chromiumZoom
                let reportedScale = tab.isNativeInternalPage ? 1.0 : max(1.0, tab.pageScale)
                scaleTracker.begin(currentScale: reportedScale)
                scaleTracker.cumulativePassThroughMag = pinchAccum
                return false
            }
        }

        switch mode {
        case .chromiumZoom:
            if ended {
                mode = .idle
                tab.refreshPageScaleFromEngine()
                return false
            }
            if (e.timestamp - lastEngineScaleRefreshTime) >= 0.032 {
                lastEngineScaleRefreshTime = e.timestamp
                tab.refreshPageScaleFromEngine()
            }
            let reportedScale = tab.isNativeInternalPage ? 1.0 : max(1.0, tab.pageScale)
            let shouldOvershoot = scaleTracker.evaluateInwardCrossing(
                magnification: e.magnification,
                reportedScale: reportedScale,
                time: e.timestamp
            )
            // With immediate native zoom, keep sending inward deltas until
            // Chromium reports the floor. Predicting the crossing can strand
            // the viewport at 1.005x and trigger a second zoom on release.
            let reachedFloor = pinchWidget == nil || reportedScale <= 1.001
            if shouldOvershoot && reachedFloor && !tab.isNativeInternalPage && !tab.pageConsumesPinchZoom {
                // Telemetry rounds tiny residuals down to 1x. Clamp the native
                // viewport and start the elastic transform on the same tick.
                // The overshoot path consumes this event, so route it only once.
                if let widget = pinchWidget, widget.window === e.window {
                    widget.magnify(with: e)
                }
                // Defer Emulation.resetPageScaleFactor until release so DevTools IPC never stalls mid-pinch.
                if reportedScale > 1.001 {
                    needsResetPageScaleOnEnd = true
                }
                mode = .pageOvershoot
                overshootAccum = 0.0
                overshootScaleCurrent = 1.0
                overshootVelocity = 0.0
                overshootLastTime = e.timestamp
                overshootAnchorInWindow = e.locationInWindow
                fallthrough
            }
            return false

        case .pageOvershoot:
            if ended {
                if twoFingersHeld {
                    // 2+ physical fingers are still touching the trackpad: hold rubber-band until fingers lift.
                    pendingOvershootEndOnPhysicalRelease = true
                    overshootVelocity = 0.0
                    let forwardEnd = beganPassedToChromium
                    beganPassedToChromium = false
                    return !forwardEnd
                }
                mode = .idle
                pendingOvershootEndOnPhysicalRelease = false
                let pauseDt = e.timestamp - overshootLastTime
                let releaseVel: CGFloat = (pauseDt > 0.05 && abs(e.magnification) < 0.0001) ? 0.0 : overshootVelocity
                finishPageOvershoot(tab: tab, velocity: releaseVel)
                return !beganPassedToChromium
            }
            pendingOvershootEndOnPhysicalRelease = false
            let nextAccum = overshootAccum + e.magnification

            if nextAccum > Self.overshootExitHysteresis {
                // User genuinely reversed outward past 1.0x: hand back cleanly to Chromium zoom.
                let excess = nextAccum - Self.overshootExitHysteresis
                overshootAccum = 0.0
                overshootScaleCurrent = 1.0
                overshootVelocity = 0.0
                tab.setPageOvershootScale(1.0)
                needsResetPageScaleOnEnd = false
                scaleTracker.resumeFromOvershoot(initialPositiveMag: excess, time: e.timestamp)
                mode = .chromiumZoom
                return false
            }

            if nextAccum >= 0 {
                // Inside 0...hysteresis band: visually sit cleanly at exact 1.0x (never frozen below 1.0x)
                // while absorbing tiny trackpad micro-jitter before handing back to Chromium.
                overshootAccum = nextAccum
                if overshootScaleCurrent < 0.9999 {
                    overshootScaleCurrent = 1.0
                    overshootVelocity = 0.0
                    overshootLastTime = e.timestamp
                    tab.setPageOvershootScale(1.0)
                }
                return true
            }

            applyOvershootTick(deltaMag: e.magnification, timestamp: e.timestamp, tab: tab)
            return true

        case .swallow:
            if ended {
                mode = .idle
                return !beganPassedToChromium
            }
            return true

        case .openingOverview, .closingOverview:
            let opening = (mode == .openingOverview)
            let nextRatio = computeOpticalPinchRatio(accum: pinchAccum, opening: opening, overview: overview)
            let dt = max(0.004, e.timestamp - pinchLastTime)
            if ended && dt > 0.05 && abs(e.magnification) < 0.0001 {
                // Fingers paused >50ms before lifting: drop stale momentum so a cancelled pinch never snaps forward.
                pinchVelocity = 0
            } else {
                pinchVelocity = pinchVelocity * 0.45 + ((nextRatio - pinchProgress) / CGFloat(dt)) * 0.55
            }
            pinchLastTime = e.timestamp
            pinchProgress = nextRatio
            if !ended {
                applyPinchFrame(ratio: nextRatio, overview: overview)
                return true
            }
            mode = .idle
            finishPinchTransition(opening: opening, context: context)
            return !beganPassedToChromium

        case .idle, .undecided:
            return false
        }
    }

    // MARK: - Optical Math & Spring Transitions

    static func rubberBand(_ overflow: CGFloat, dimension: CGFloat) -> CGFloat {
        guard overflow > 0, dimension > 0 else { return 0 }
        return (1.0 - 1.0 / (overflow * rubberBandConstant / dimension + 1.0)) * dimension
    }

    static func inverseRubberBand(_ offset: CGFloat, dimension: CGFloat) -> CGFloat {
        guard offset > 0, dimension > 0 else { return 0 }
        let clamped = min(offset, dimension * 0.995)
        return (dimension / rubberBandConstant) * (clamped / (dimension - clamped))
    }

    static func overshootScale(forAccum accum: CGFloat) -> CGFloat {
        guard accum < 0 else { return 1.0 }
        return max(minOvershootScale, 1.0 - rubberBand(-accum, dimension: overshootDimension))
    }

    static func unitVelocity(widthVelocity dw: CGFloat, from: NSRect, to: NSRect, cap: Double) -> Double {
        let d = to.width - from.width
        guard abs(d) > 2 else { return 0 }
        return min(cap, max(-6, Double(dw / d)))
    }

    func computeOpticalPinchRatio(accum: CGFloat, opening: Bool, overview: TabOverviewView) -> CGFloat {
        let page = overview.fullPageRect
        let card = overview.cardRect(for: pinchTabID)
        let minRatio = max(0.12, min(0.9, card.width / max(1, page.width)))
        var ratio = opening ? exp(accum * 2.25) : (minRatio * exp(accum * 2.25))
        if ratio < minRatio {
            ratio = minRatio - Self.rubberBand(minRatio - ratio, dimension: minRatio * 0.16)
        } else if ratio > 1.0 {
            ratio = 1.0 + Self.rubberBand(ratio - 1.0, dimension: 0.065)
        }
        return max(0.08, ratio)
    }

    private func applyPinchFrame(ratio: CGFloat, overview: TabOverviewView) {
        let page = overview.fullPageRect
        let card = overview.cardRect(for: pinchTabID)
        let minRatio = max(0.12, min(0.9, card.width / max(1, page.width)))
        let span = max(0.001, 1.0 - minRatio)
        let t = (1.0 - ratio) / span
        let posT = max(0.0, min(1.0, t))
        overview.setInteractiveZoomFrame(Self.pinchFrame(ratio: ratio, posT: posT, page: page, card: card), backdrop: posT)
    }

    /// The zooming page's rect for a pinch ratio. Its shape morphs from the page's to the card's as it travels, and
    /// at the card's width it IS the card rect: the card's title never slides up under the toolbar mid-pinch, and
    /// neither releasing (spring to the card) nor starting a pinch-out from the grid jumps the card's height.
    static func pinchFrame(ratio: CGFloat, posT: CGFloat, page: NSRect, card: NSRect) -> NSRect {
        let w = page.width * ratio
        let pageShapeH = page.height * ratio
        let cardShapeH = card.height * (w / max(1, card.width))
        let h = pageShapeH + (cardShapeH - pageShapeH) * posT
        let cx = page.midX + (card.midX - page.midX) * posT
        // Safari 27.3 pinch (60 fps capture): the page body's top edge stays pinned
        // under the toolbar (the card header starts hidden behind it) and the card shrinks about the top-centre, then
        // glides to its slot. Centring it vertically made the card drop down and climb back up to the grid.
        let y = page.minY + (card.minY - page.minY) * posT
        return NSRect(x: cx - w * 0.5, y: y, width: w, height: h)
    }

    private func finishPinchTransition(opening: Bool, context: Context) {
        let overview = context.tabOverviewView
        let ratio = pinchProgress
        let v = pinchVelocity
        let page = overview.fullPageRect
        let card = overview.cardRect(for: pinchTabID)
        let minRatio = max(0.12, min(0.9, card.width / max(1, page.width)))
        let span = max(0.001, 1.0 - minRatio)
        let t = (1.0 - ratio) / span
        let projectedRatio = ratio + v * 0.16
        let projectedT = (1.0 - projectedRatio) / span

        if Self.debugPinch {
            fputs("[pinch] finish opening=\(opening) ratio=\(ratio) t=\(t) v=\(v) projT=\(projectedT)\n", stderr)
        }

        let from = overview.zoomRect
        let widthVel = page.width * v

        if opening {
            // Pinching inward from page (t: 0 -> 1). Reversing back outward (v > 0.10) cancels unless already near grid.
            let commit: Bool
            if v > 0.10 {
                commit = t > 0.72 && projectedT > 0.55
            } else if v < -0.10 {
                commit = projectedT > 0.42
            } else {
                commit = t > 0.50
            }
            overviewOpenTarget = commit
            context.onUpdateToolbarForOverview(commit)
            let target = commit ? card : page
            let v0 = Self.unitVelocity(widthVelocity: widthVel, from: from, to: target, cap: commit ? 12 : 10)
            overview.springZoom(
                to: target,
                backdrop: commit ? 1.0 : 0.0,
                duration: commit ? SafariMetrics.tabOverviewOpenDuration : SafariMetrics.tabOverviewCloseDuration,
                bounce: commit ? 0.06 : 0.0,
                velocity: v0
            ) { [weak self] in
                guard let self else { return }
                overview.endZoomTransition(keepPresented: self.overviewOpenTarget)
            }
        } else {
            // Pinching outward from Tab Overview into a tab (t: 1 -> 0). Reversing back inward (v < -0.10)
            // cancels cleanly back to Tab Overview instead of committing into the page.
            let commit: Bool
            if v < -0.10 {
                commit = t < 0.28 && projectedT < 0.45
            } else if v > 0.10 {
                commit = projectedT < 0.58
            } else {
                commit = t < 0.50
            }
            let target = commit ? page : card
            let v0 = Self.unitVelocity(widthVelocity: widthVel, from: from, to: target, cap: 12)
            let chosenTabID = pinchTabID
            overviewOpenTarget = !commit
            context.onUpdateToolbarForOverview(!commit)
            if !commit {
                overview.onCancelPinchSelectTab?()
            }
            overview.springZoom(
                to: target,
                backdrop: commit ? 0.0 : 1.0,
                duration: commit ? SafariMetrics.tabOverviewCloseDuration : SafariMetrics.tabOverviewOpenDuration,
                bounce: commit ? 0.0 : 0.05,
                velocity: v0
            ) { [weak self] in
                guard self != nil else { return }
                if commit, let tid = chosenTabID, tid != context.activeTab.tabID {
                    context.onSelectTabByID(tid)
                }
                overview.endZoomTransition(keepPresented: !commit)
            }
        }
    }
}
