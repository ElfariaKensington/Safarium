import AppKit
import Darwin
import ObjectiveC.runtime
import QuartzCore

/// macOS 120 Hz root elastic scrolling, Pull-to-Refresh (`NSRefreshController` model), and keyboard
/// `Space` / `Shift+Space` paging controller modeled on Apple WebKit's `WebCore::ScrollingEffectsController`,
/// `WebCore::ScrollAnimationRubberBand`, and `WebCore::KeyboardScrollingAnimator`, backed by AppKit's
/// elasticity SPI. Inner overflow scrollers (`[data-sx-oby]` / `[data-sx-obx]`) report `canInnerScroll`
/// and rubber-band independently on Chromium's 120 Hz compositor (`OverscrollEffectOnNonRootScrollers`).
final class ElasticScrollEngine: NSObject {

    // MARK: - AppKit Elasticity SPI (`NSScrollViewSPI.h`)

    enum AppKitElasticity {
        private typealias HyperbolicFn = @convention(c) (CGFloat, CGFloat, CGFloat) -> CGFloat
        private typealias ElasticTimeFn = @convention(c) (CGFloat, CGFloat, Double) -> CGFloat

        private static let appKitHandle: UnsafeMutableRawPointer? = {
            let path = "/System/Library/Frameworks/AppKit.framework/AppKit"
            return dlopen(path, RTLD_LAZY | RTLD_NOLOAD) ?? dlopen(path, RTLD_LAZY)
        }()

        private static let elasticForReboundFn: HyperbolicFn? = {
            guard let h = appKitHandle,
                  let sym = dlsym(h, "_NSHyperbolicElasticDeltaForReboundDelta") else { return nil }
            return unsafeBitCast(sym, to: HyperbolicFn.self)
        }()

        private static let reboundForElasticFn: HyperbolicFn? = {
            guard let h = appKitHandle,
                  let sym = dlsym(h, "_NSHyperbolicReboundDeltaForElasticDelta") else { return nil }
            return unsafeBitCast(sym, to: HyperbolicFn.self)
        }()

        private static let elasticForTimeFn: ElasticTimeFn? = {
            guard let h = appKitHandle,
                  let sym = dlsym(h, "_NSElasticDeltaForTimeDelta") else { return nil }
            return unsafeBitCast(sym, to: ElasticTimeFn.self)
        }()

        /// `NSScrollingBehaviorHyperbolicCoefficientTouch` (`0.55` Safari direct-stretch slope).
        static let defaultHyperbolicCoefficient: CGFloat = {
            if let h = appKitHandle,
               let sym = dlsym(h, "NSScrollingBehaviorHyperbolicCoefficientTouch") {
                let value = sym.assumingMemoryBound(to: CGFloat.self).pointee
                if value.isFinite && value > 0.05 && value <= 1.0 {
                    return value
                }
            }
            return 0.55
        }()

        /// Forward rubber-band curve `_NSHyperbolicElasticDeltaForReboundDelta(force, c, viewportLength)`.
        static func hyperbolicElasticDelta(
            forReboundDelta force: CGFloat,
            coefficient c: CGFloat = defaultHyperbolicCoefficient,
            viewportLength L: CGFloat
        ) -> CGFloat {
            guard force != 0, L > 0, c > 0 else { return 0 }
            if let fn = elasticForReboundFn {
                return fn(force, c, L)
            }
            let mag = abs(force)
            let damped = (c * mag * L) / (L + c * mag)
            return force < 0 ? -damped : damped
        }

        /// Exact inverse `_NSHyperbolicReboundDeltaForElasticDelta(stretch, c, viewportLength)`.
        static func hyperbolicReboundDelta(
            forElasticDelta stretch: CGFloat,
            coefficient c: CGFloat = defaultHyperbolicCoefficient,
            viewportLength L: CGFloat
        ) -> CGFloat {
            guard stretch != 0, L > 0, c > 0 else { return 0 }
            if let fn = reboundForElasticFn {
                return fn(stretch, c, L)
            }
            let clamped = min(abs(stretch), max(0, L - 1.0))
            let denom = c * max(1.0, L - clamped)
            let force = (clamped * L) / denom
            return stretch < 0 ? -force : force
        }

        /// Time-domain bounce & snapback `_NSElasticDeltaForTimeDelta(initialPosition, initialVelocity, elapsedTime)`.
        static func elasticDelta(
            initialPosition: CGFloat,
            initialVelocity: CGFloat,
            elapsedTime: Double
        ) -> CGFloat {
            let t = max(0.0, elapsedTime)
            if let fn = elasticForTimeFn {
                return fn(initialPosition, initialVelocity, t)
            }
            let term = initialPosition - CGFloat(0.31 * Double(initialVelocity) * t)
            return term * CGFloat(Foundation.exp(-12.5 * t))
        }
    }

    // MARK: - Public Types

    enum SyntheticScrollPhase: Equatable {
        case began
        case changed
        case ended
    }

    struct PageScrollMetrics: Equatable {
        var scrollY: CGFloat = 0
        var contentHeight: CGFloat = 0
        var viewportHeight: CGFloat = 0
        var canInnerScrollUp: Bool = false
        var canInnerScrollDown: Bool = false
        var isReloadableWebPage: Bool = false
        var isPageLoading: Bool = false
        var pageScale: CGFloat = 1.0
        var pageZoomFactor: CGFloat = 1.0

        var maxScrollY: CGFloat {
            max(0, contentHeight - viewportHeight)
        }

        var isVerticallyScrollable: Bool {
            maxScrollY > 0.5
        }

        func isAtTopEdge(tolerance: CGFloat = 0.5) -> Bool {
            scrollY <= tolerance && !canInnerScrollUp
        }

        func isAtBottomEdge(tolerance: CGFloat = 0.5) -> Bool {
            scrollY >= maxScrollY - tolerance && !canInnerScrollDown
        }
    }

    // MARK: - WebKit & Refresh-Controller Parameters

    private enum Parameters {
        static let velocityZeroingTimeout: TimeInterval = 0.100
        static let velocityWindowDuration: TimeInterval = 0.040
        static let minVelocitySampleDuration: TimeInterval = 1.0 / 120.0
        static let maxMomentumVelocity: CGFloat = 12_000.0
        static let minBounceImpactVelocity: CGFloat = 80.0
        /// Momentum can reach the edge on the shell's estimate a few frames before Chromium paints it, or early when
        /// virtualized content expands above the viewport. Keep forwarding momentum until the renderer actually
        /// reports the edge, sliding this silent timeout forward while telemetry still progresses toward the edge;
        /// if no edge arrives within this silent window, cancel cleanly instead of firing a delayed ghost bounce.
        static let edgeArrivalSilentHold: CFTimeInterval = 0.085
        /// Hard upper bound while actively scrolling through virtualized height shifts or queued wheel deltas.
        static let edgeArrivalMaxTotalHold: CFTimeInterval = 0.450
        /// Display ticks between the renderer reporting the edge and that frame reaching the screen.
        static let edgeArrivalPresentTicks = 1
        static let axisLockDecayTimeConstant: TimeInterval = 0.120
        static let minViewportLength: CGFloat = 320.0
        static let maxStretchFraction: CGFloat = 0.45
        static let rubberBandMinElapsedBeforeSettle: TimeInterval = 0.024
        static let rubberBandSettleEpsilon: CGFloat = 0.22

        /// WebKit `NSRefreshController` / Safari 27.3 Pull-to-Refresh geometry & timing.
        static let refreshRevealOffset: CGFloat = 26.0
        static let refreshFullOpacityOffset: CGFloat = 52.0
        static let refreshTriggerOffset: CGFloat = 106.0
        static let refreshFlingProgressDenominator: CGFloat = 162.0
        static let refreshHoldOffset: CGFloat = 68.0
        static let refreshDismissOmega: CGFloat = 15.0
        static let refreshFadeHighOffset: CGFloat = 66.0
        static let refreshFadeLowOffset: CGFloat = 22.0
        static let refreshPopDuration: TimeInterval = 0.155
        static let refreshPopPeakTime: TimeInterval = 0.055
        static let refreshPopPeakScale: CGFloat = 1.28
        static let refreshSpinFPS: Double = 20.0
        static let refreshMinSpinDuration: TimeInterval = 0.45
        static let refreshMaxSpinTimeout: TimeInterval = 12.0

        /// WebKit `Scrollbar::pageStep` (`max(visibleH * 0.875, visibleH - 40)`).
        static let pageStepFraction: CGFloat = 0.875
        static let pageStepOverlap: CGFloat = 40.0
        /// Line step for Up/Down arrow elastic scrolling.
        static let lineStepDistance: CGFloat = 56.0
        /// Critically damped spring-momentum Space scroll (`zeta = 1.0`, `omega = 15.0` -> smooth ease-out with zero bounce when stopping).
        static let keyboardSpringOmega: CGFloat = 15.0
        static let keyboardSpringZeta: CGFloat = 1.0
        static let keyboardLaunchVelocityFactor: CGFloat = 3.2
        static let keyboardMomentumChainWindow: TimeInterval = 0.55
        static let keyboardMaxMomentumChain: CGFloat = 5.0
        static let keyboardMaxQueuedPages: CGFloat = 7.0
        static let keyboardSettleDistanceEpsilon: CGFloat = 0.30
        static let keyboardSettleVelocityEpsilon: CGFloat = 10.0
    }

    // MARK: - Animation & Refresh State (`ScrollAnimationRubberBand` + `NSRefreshController`)

    private struct RubberBandAnimationState {
        var startTime: CFTimeInterval
        var initialStretchY: CGFloat
        var initialScrollVelocityY: CGFloat
        /// WebKit `m_targetOverscroll` (`0` normally, `-68 pt` while Pull-to-Refresh is holding).
        var targetStretchY: CGFloat
        /// Pull-to-Refresh dismissal starts from a resting hold: a critically damped curve with zero initial slope.
        /// AppKit's elastic decay has its peak speed at t = 0, which read as a ~23 pt jump the frame the reload ended.
        var easeFromRest: Bool = false
        /// Set while a momentum edge arrival waits for the renderer to reach the edge (`edgeArrivalSilentHold`).
        var edgeHoldDeadline: CFTimeInterval? = nil
        var edgeHoldMaxDeadline: CFTimeInterval = 0
        var edgeHoldStartedAt: CFTimeInterval = 0
        var edgeReportedTicks = 0
    }

    private enum RefreshControlState {
        case hidden
        case pullingDirect
        case pullingMomentum
        case refreshing(triggeredAt: CFTimeInterval, pageLoadObserved: Bool)
        case dismissing(triggeredAt: CFTimeInterval)
    }

    private struct KeyboardGlideState {
        var lastFrameTime: CFTimeInterval
        var scrollSign: CGFloat
        var remainingScrollDeltaY: CGFloat
        var currentScrollVelocityY: CGFloat
        var peakForwardSpeed: CGFloat
        var isStartPage: Bool
        var emittedBegan: Bool
        var hasLiveTelemetry: Bool = false
        /// Non-nil for discrete Space taps (`isRepeat == false`) so rapid repeated taps stay at single-tap
        /// peak speed rather than ramping spring momentum; cleared to `nil` when Space is held (`isRepeat == true`).
        var maxSpeedCap: CGFloat? = nil
    }

    private struct VelocitySample {
        var timestamp: TimeInterval
        var scrollDeltaY: CGFloat
    }

    // MARK: - Public Callbacks & State

    var obscuredTopInset: CGFloat = 0
    var onTriggerRefresh: (() -> Void)?
    var onSyntheticScroll: ((CGFloat, SyntheticScrollPhase) -> Void)?
    var onElasticInteractionChanged: ((Bool) -> Void)?
    var onOverscrollChanged: ((CGFloat) -> Void)?

    /// Screen-space vertical displacement (`> 0` = top overhang shifting page DOWN, `< 0` = bottom overhang shifting page UP).
    var currentOverscrollY: CGFloat {
        -stretchY
    }

    var isOverscrolling: Bool {
        abs(stretchY) > 0.01
    }

    private(set) var isElasticInteractionActive: Bool = false
    private(set) var metrics = PageScrollMetrics()
    private(set) var estimatedScrollY: CGFloat = 0

    var isAnimatingRubberBand: Bool {
        rubberBandAnimation != nil
    }

    var isAnimatingKeyboardScroll: Bool {
        keyboardGlide != nil
    }

    // MARK: - Private State (`ScrollingEffectsController`)

    private weak var targetView: NSView?
    private weak var spinnerView: PullToRefreshView?
    private var displayLink: CADisplayLink?
    /// Keeps the display link ticking while momentum nears an edge (see `warmDisplayLinkIfNearingEdge`).
    private var displayLinkWarmUntil: CFTimeInterval = 0

    /// WebKit scroll-space overhang (`< 0` = top overhang, `> 0` = bottom overhang).
    private var stretchY: CGFloat = 0
    private var stretchScrollForceY: CGFloat = 0
    private var residualForwardDeltaY: CGFloat?

    private var inScrollGesture: Bool = false
    private var gestureBeganAtTop: Bool = false
    private var momentumScrollInProgress: Bool = false
    /// Signed direction of active in-bounds trackpad scroll or momentum (`-1` up toward 0,
    /// `+1` down toward maxScrollY, `0` idle). Prevents delayed main-thread renderer telemetry
    /// from snapping `estimatedScrollY` backwards mid-fling and leaking excess deltas past the edge.
    private var activeTrackpadScrollSign: CGFloat = 0
    private var lastTelemetryScrollY: CGFloat = 0
    private var lastTelemetryProgressAt: CFTimeInterval = 0
    /// Signed direction of residual OS momentum currently ignored (`-1` = upward at top edge,
    /// `+1` = downward at bottom edge, `0` = none). Opposing momentum immediately clears it.
    private var ignoredMomentumSign: CGFloat = 0
    /// Edge sign (`-1` top, `+1` bottom) whose pending edge hold timed out on the current momentum stream.
    /// Prevents trailing momentum events from the same fling from re-arming a new edge hold and firing a late bounce.
    private var stalledEdgeHoldSign: CGFloat = 0
    /// True ONLY while the active unbroken direct-touch drag itself pulled into overscroll
    /// (so easing fingers slightly back without lifting still unwinds 1:1). False for any
    /// momentum/Space bounce or fresh gesture opposing an existing overshoot.
    private var directDragInitiatedStretch: Bool = false
    /// True when the active direct-touch gesture forwarded events (e.g. `.began`) to Chromium,
    /// so `.ended`/`.cancelled` also passes through to keep Chromium's gesture stream balanced.
    private var gestureForwardedToChromium: Bool = false
    /// True when `.mayBegin` was forwarded to Chromium in the current gesture.
    private var mayBeginForwardedToChromium: Bool = false
    /// True when the active momentum stream forwarded events to Chromium.
    private var momentumForwardedToChromium: Bool = false
    /// True when the first forwarded direct-touch event after a swallowed `.began` must be promoted to `.began`.
    private var needsSynthesizedBeganBeforeForward: Bool = false
    /// True when the first forwarded momentum event after a swallowed `momentumPhase == .began` must be promoted.
    private var needsSynthesizedMomentumBeganBeforeForward: Bool = false
    /// Accumulates small same-direction landing tremor during an active recoil before latching direct pull.
    private var directDragSameDirectionPullAccum: CGFloat = 0
    private var gestureLatchedToInnerUp: Bool = false
    private var gestureLatchedToInnerDown: Bool = false

    private var cumulativeGestureDelta: CGPoint = .zero
    private var lastGestureTimestamp: TimeInterval = 0
    private var velocitySamples: [VelocitySample] = []

    private var rubberBandAnimation: RubberBandAnimationState?
    private var refreshState: RefreshControlState = .hidden
    private var keyboardGlide: KeyboardGlideState?
    private var spaceMomentumChain: CGFloat = 0
    private var lastSpaceTriggerTime: CFTimeInterval = 0
    private var lastSpaceScrollSign: CGFloat = 0
    private var spaceRepeatLatchedEdgeSign: CGFloat = 0

    // MARK: - Lifecycle & Attachment

    func attach(targetView: NSView, spinnerView: PullToRefreshView) {
        self.targetView = targetView
        self.spinnerView = spinnerView
        targetView.wantsLayer = true
        spinnerView.render(state: .hidden)
        applyLayerTranslation()
        updateDisplayLinkRunningState()
    }

    func invalidate() {
        cancelKeyboardGlide(emitEnded: false)
        rubberBandAnimation = nil
        refreshState = .hidden
        tearDownDisplayLink()
        stretchY = 0
        stretchScrollForceY = 0
        residualForwardDeltaY = nil
        ignoredMomentumSign = 0
        stalledEdgeHoldSign = 0
        directDragInitiatedStretch = false
        gestureForwardedToChromium = false
        momentumForwardedToChromium = false
        applyLayerTranslation()
        spinnerView?.render(state: .hidden)
        updateInteractionState()
    }

    func resetImmediately() {
        cancelKeyboardGlide(emitEnded: true)
        rubberBandAnimation = nil
        refreshState = .hidden
        inScrollGesture = false
        gestureBeganAtTop = false
        momentumScrollInProgress = false
        activeTrackpadScrollSign = 0
        ignoredMomentumSign = 0
        stalledEdgeHoldSign = 0
        directDragInitiatedStretch = false
        directDragSameDirectionPullAccum = 0
        gestureForwardedToChromium = false
        mayBeginForwardedToChromium = false
        momentumForwardedToChromium = false
        needsSynthesizedBeganBeforeForward = false
        needsSynthesizedMomentumBeganBeforeForward = false
        gestureLatchedToInnerUp = false
        gestureLatchedToInnerDown = false
        cumulativeGestureDelta = .zero
        lastGestureTimestamp = 0
        velocitySamples.removeAll(keepingCapacity: true)
        residualForwardDeltaY = nil
        stretchScrollForceY = 0
        setStretchY(0)
        spinnerView?.render(state: .hidden)
        updateDisplayLinkRunningState()
        updateInteractionState()
    }

    // MARK: - Page Telemetry & Refresh Lifecycle

    func setReloadableWebPage(_ isReloadable: Bool) {
        metrics.isReloadableWebPage = isReloadable
        if !isReloadable {
            refreshState = .hidden
            spinnerView?.render(state: .hidden)
        }
    }

    func notifyPageLoadingStateChanged(isLoading: Bool) {
        metrics.isPageLoading = isLoading
        if case .refreshing(let triggeredAt, let observed) = refreshState {
            // Only mark the triggered reload as observed once Chromium actually starts loading (`isLoading == true`);
            // a stale `isLoading == false` event before the reload begins must NEVER dismiss the spinner early.
            let nextObserved = observed || isLoading
            refreshState = .refreshing(triggeredAt: triggeredAt, pageLoadObserved: nextObserved)
            updateDisplayLinkRunningState()
        }
    }

    func updateMetrics(
        scrollY: CGFloat,
        contentHeight: CGFloat,
        viewportHeight: CGFloat,
        canInnerScrollUp: Bool,
        canInnerScrollDown: Bool,
        isReloadableWebPage: Bool,
        isPageLoading: Bool,
        pageScale: CGFloat = 1.0,
        pageZoomFactor: CGFloat = 1.0,
        resyncEstimate: Bool = true,
        now: CFTimeInterval? = nil
    ) {
        // Trackpad scroll deltas arrive in AppKit screen points (DIPs), while Blink reports scrollY,
        // contentHeight, and viewportHeight in CSS pixels (with scrollY = window.scrollY + visualViewport.offsetTop).
        // 1 CSS pixel maps to `pageZoomFactor * visualViewport.scale` screen points, and the layout viewport
        // height maps to `viewportHeight * pageZoomFactor` screen points:
        //   maxScrollY = contentHeight * zoom * scale - viewportHeight * zoom == (contentHeight - vv.height) * zoom * scale
        // so mid-page panning tracks Chromium 1:1 across both browser zoom (`Cmd +/-`) and trackpad pinch zoom.
        let zoom = max(0.25, pageZoomFactor)
        let scale = max(1.0, pageScale)
        let totalScale = zoom * scale
        let clampedViewport = max(0, viewportHeight * zoom)
        let clampedContent = max(clampedViewport, contentHeight * totalScale)
        let maxScroll = max(0, clampedContent - clampedViewport)
        let clampedScrollY = min(max(0, scrollY * totalScale), maxScroll)
        let scaleChanged = abs(scale - metrics.pageScale) > 0.001 || abs(zoom - metrics.pageZoomFactor) > 0.001
        let ts = now ?? CACurrentMediaTime()

        let prevTelemetryScrollY = lastTelemetryScrollY
        if activeTrackpadScrollSign < 0 && clampedScrollY < prevTelemetryScrollY - 0.5 {
            lastTelemetryProgressAt = ts
        } else if activeTrackpadScrollSign > 0 && clampedScrollY > prevTelemetryScrollY + 0.5 {
            lastTelemetryProgressAt = ts
        }
        lastTelemetryScrollY = clampedScrollY

        metrics = PageScrollMetrics(
            scrollY: clampedScrollY,
            contentHeight: clampedContent,
            viewportHeight: clampedViewport,
            canInnerScrollUp: canInnerScrollUp,
            canInnerScrollDown: canInnerScrollDown,
            isReloadableWebPage: isReloadableWebPage,
            isPageLoading: isPageLoading,
            pageScale: scale,
            pageZoomFactor: zoom
        )

        if resyncEstimate, var held = rubberBandAnimation, held.edgeHoldDeadline != nil {
            let sign: CGFloat = held.initialScrollVelocityY < 0 ? -1 : 1
            let movedTowardEdge = (sign < 0 && clampedScrollY < prevTelemetryScrollY - 0.5)
                || (sign > 0 && clampedScrollY > prevTelemetryScrollY + 0.5)
            if rendererReportsEdge(scrollSign: sign) {
                ignoredMomentumSign = sign
                momentumScrollInProgress = false
            } else if movedTowardEdge {
                held.edgeHoldDeadline = min(held.edgeHoldMaxDeadline, ts + Parameters.edgeArrivalSilentHold)
                rubberBandAnimation = held
            }
        }

        let shouldResync = resyncEstimate || (scaleChanged && !isOverscrolling && !isAnimatingRubberBand)
        if shouldResync {
            if var glide = keyboardGlide, !glide.isStartPage {
                glide.hasLiveTelemetry = true
                let hitRealTop = glide.scrollSign < 0 && !canInnerScrollUp && clampedScrollY <= 0.5
                let hitRealBottom = glide.scrollSign > 0 && !canInnerScrollDown && maxScroll > 0.5 && clampedScrollY >= maxScroll - 0.5
                if hitRealTop || hitRealBottom {
                    if glide.emittedBegan {
                        onSyntheticScroll?(0, .ended)
                    }
                    keyboardGlide = nil
                    estimatedScrollY = hitRealTop ? 0 : maxScroll
                    spaceRepeatLatchedEdgeSign = glide.scrollSign
                    spaceMomentumChain = 0
                    let minEdgeImpact = min(2_200.0, glide.peakForwardSpeed * 0.34)
                    let impactSpeed = max(abs(glide.currentScrollVelocityY), minEdgeImpact)
                    if ScrollDebugLog.isEnabled {
                        ScrollDebugLog.write(String(
                            format: "spaceEdge telemetry sign=%.0f v=%.0f sy=%.1f",
                            glide.scrollSign, impactSpeed, clampedScrollY
                        ))
                    }
                    if impactSpeed >= Parameters.minBounceImpactVelocity {
                        startRubberBandAnimation(
                            initialScrollVelocityY: glide.scrollSign * impactSpeed,
                            initialStretchY: 0,
                            targetStretchY: 0
                        )
                    }
                    updateDisplayLinkRunningState()
                    updateInteractionState()
                } else {
                    let maxLead = max(48.0, abs(glide.currentScrollVelocityY) * 0.018)
                    if glide.scrollSign < 0 {
                        estimatedScrollY = min(clampedScrollY, max(clampedScrollY - maxLead, estimatedScrollY))
                    } else {
                        estimatedScrollY = max(clampedScrollY, min(clampedScrollY + maxLead, estimatedScrollY))
                    }
                    estimatedScrollY = min(max(0, estimatedScrollY), maxScroll)
                    keyboardGlide = glide
                }
            } else if keyboardGlide == nil {
                if (inScrollGesture || momentumScrollInProgress),
                   activeTrackpadScrollSign != 0,
                   !isOverscrolling,
                   !isAnimatingRubberBand,
                   !scaleChanged {
                    // During an active scroll/fling, renderer JS telemetry lags Chromium's 120 Hz compositor by
                    // 2-15 frames on busy pages. Accept telemetry immediately when the renderer is ahead of our
                    // estimate (e.g. reached the edge early), and allow small sub-24pt direct-touch corrections,
                    // but never snap `estimatedScrollY` backwards on stale delayed telemetry while the renderer
                    // is still progressing in the gesture direction; only pull back if telemetry has been
                    // completely stationary (>180 ms, e.g. wheel `preventDefault()`).
                    let staleThreshold: CGFloat = momentumScrollInProgress ? 0.5 : 24.0
                    let isStaleUp = activeTrackpadScrollSign < 0 && clampedScrollY > estimatedScrollY + staleThreshold
                    let isStaleDown = activeTrackpadScrollSign > 0 && clampedScrollY < estimatedScrollY - staleThreshold
                    if (isStaleUp || isStaleDown) && (ts - lastTelemetryProgressAt) < 0.180 {
                        estimatedScrollY = min(max(0, estimatedScrollY), maxScroll)
                    } else {
                        estimatedScrollY = clampedScrollY
                    }
                } else {
                    estimatedScrollY = clampedScrollY
                }
            } else {
                estimatedScrollY = min(max(0, estimatedScrollY), maxScroll)
            }
        } else {
            estimatedScrollY = min(max(0, estimatedScrollY), maxScroll)
        }
        if spaceRepeatLatchedEdgeSign < 0 && (estimatedScrollY > 1.0 || canInnerScrollUp) {
            spaceRepeatLatchedEdgeSign = 0
        } else if spaceRepeatLatchedEdgeSign > 0 && (estimatedScrollY < maxScroll - 1.0 || canInnerScrollDown) {
            spaceRepeatLatchedEdgeSign = 0
        }
    }

    func takeResidualForwardDeltaY() -> CGFloat? {
        defer { residualForwardDeltaY = nil }
        return residualForwardDeltaY
    }

    func takeNeedsSynthesizedBeganBeforeForward() -> Bool {
        defer { needsSynthesizedBeganBeforeForward = false }
        return needsSynthesizedBeganBeforeForward
    }

    func takeNeedsSynthesizedMomentumBeganBeforeForward() -> Bool {
        defer { needsSynthesizedMomentumBeganBeforeForward = false }
        return needsSynthesizedMomentumBeganBeforeForward
    }

    /// True if Chromium received `.mayBegin` without `.began` before an absorbed `.ended`/`.cancelled`.
    func takeShouldCloseOrphanedMayBegin() -> Bool {
        guard mayBeginForwardedToChromium, !gestureForwardedToChromium else {
            mayBeginForwardedToChromium = false
            return false
        }
        mayBeginForwardedToChromium = false
        return true
    }

    // MARK: - Wheel & Gesture Entry Points

    func handleScrollWheel(_ event: NSEvent) -> Bool {
        residualForwardDeltaY = nil

        if MotionPreference.reduced {
            if isOverscrolling || isAnimatingRubberBand || isAnimatingKeyboardScroll {
                resetImmediately()
            }
            if event.hasPreciseScrollingDeltas {
                estimatedScrollY = clampScrollY(estimatedScrollY - event.scrollingDeltaY)
            }
            return false
        }

        let ts = event.timestamp > 0 ? event.timestamp : CACurrentMediaTime()

        if !event.hasPreciseScrollingDeltas && event.phase.isEmpty && event.momentumPhase.isEmpty {
            cancelKeyboardGlide(emitEnded: true)
            let scrollDY = -event.scrollingDeltaY
            let opposesStretch = (stretchY < -0.01 && scrollDY > 0) || (stretchY > 0.01 && scrollDY < 0)
            if opposesStretch {
                recoilOvershootToZeroIfNeeded(now: ts)
                updateDisplayLinkRunningState()
                updateInteractionState()
            }
            if canStretchInScrollDirection(scrollDY) || (!isOverscrolling && !isAnimatingRubberBand) {
                estimatedScrollY = clampScrollY(estimatedScrollY + scrollDY)
            }
            return false
        }

        if !event.momentumPhase.isEmpty {
            return handleMomentumEvent(
                momentumPhase: event.momentumPhase,
                deltaX: event.scrollingDeltaX,
                deltaY: event.scrollingDeltaY,
                timestamp: ts
            )
        }

        if !event.phase.isEmpty {
            return handleDirectTouchEvent(
                phase: event.phase,
                deltaX: event.scrollingDeltaX,
                deltaY: event.scrollingDeltaY,
                timestamp: ts
            )
        }

        let discreteScrollDY = -event.scrollingDeltaY
        if canStretchInScrollDirection(discreteScrollDY) {
            estimatedScrollY = clampScrollY(estimatedScrollY + discreteScrollDY)
        }
        return false
    }

    @discardableResult
    func handleDirectTouchEvent(
        phase: NSEvent.Phase,
        deltaX: CGFloat,
        deltaY: CGFloat,
        timestamp: TimeInterval? = nil
    ) -> Bool {
        residualForwardDeltaY = nil

        if MotionPreference.reduced {
            if isOverscrolling || isAnimatingRubberBand {
                resetImmediately()
            }
            if canStretchInScrollDirection(-deltaY) {
                estimatedScrollY = clampScrollY(estimatedScrollY - deltaY)
            }
            return false
        }

        let ts = timestamp ?? CACurrentMediaTime()
        let viewportLength = effectiveViewportLength
        let coeff = AppKitElasticity.defaultHyperbolicCoefficient

        if phase == .mayBegin || phase == .began || phase == .changed {
            cancelKeyboardGlide(emitEnded: true)
        }
        // A bounce still waiting for the renderer to reach the edge has not shown yet: fingers on the trackpad take
        // over, and it must not fire later under a scroll away from the edge.
        if phase == .mayBegin || phase == .began, rubberBandAnimation?.edgeHoldDeadline != nil {
            rubberBandAnimation = nil
            if case .pullingMomentum = refreshState {
                refreshState = .hidden
                spinnerView?.render(state: .hidden)
            }
            updateDisplayLinkRunningState()
            updateInteractionState()
        }

        if phase == .mayBegin {
            if !isOverscrolling && !isAnimatingRubberBand && !momentumScrollInProgress {
                estimatedScrollY = metrics.scrollY
            }
            momentumScrollInProgress = false
            activeTrackpadScrollSign = 0
            ignoredMomentumSign = 0
            stalledEdgeHoldSign = 0
            momentumForwardedToChromium = false
            directDragInitiatedStretch = false
            gestureForwardedToChromium = true
            velocitySamples.removeAll(keepingCapacity: true)
            cumulativeGestureDelta = .zero
            lastGestureTimestamp = 0
            gestureLatchedToInnerUp = metrics.canInnerScrollUp
            gestureLatchedToInnerDown = metrics.canInnerScrollDown
            gestureBeganAtTop = estimatedScrollY <= 1.0 && !metrics.canInnerScrollUp

            if isAnimatingRubberBand && isStretchAttachedToEdge {
                rubberBandAnimation = nil
                stretchScrollForceY = AppKitElasticity.hyperbolicReboundDelta(
                    forElasticDelta: stretchY,
                    coefficient: coeff,
                    viewportLength: viewportLength
                )
                updateDisplayLinkRunningState()
                updateInteractionState()
            }
            // Always forward zero-delta `.mayBegin` so Chromium opens its wheel gesture cleanly;
            // swallowing it orphans an immediate scroll-down gesture and drops its momentum.
            mayBeginForwardedToChromium = true
            return false
        }

        if phase == .began {
            if !isOverscrolling && !isAnimatingRubberBand && !momentumScrollInProgress {
                estimatedScrollY = metrics.scrollY
            }
            inScrollGesture = true
            momentumScrollInProgress = false
            activeTrackpadScrollSign = 0
            ignoredMomentumSign = 0
            stalledEdgeHoldSign = 0
            momentumForwardedToChromium = false
            directDragInitiatedStretch = false
            directDragSameDirectionPullAccum = 0
            gestureForwardedToChromium = false
            needsSynthesizedBeganBeforeForward = false
            velocitySamples.removeAll(keepingCapacity: true)
            cumulativeGestureDelta = .zero
            lastGestureTimestamp = 0
            gestureLatchedToInnerUp = metrics.canInnerScrollUp
            gestureLatchedToInnerDown = metrics.canInnerScrollDown
            gestureBeganAtTop = (estimatedScrollY <= 1.0 && !metrics.canInnerScrollUp) || (stretchY < -0.5 && isStretchAttachedToEdge)

            if isAnimatingRubberBand && isStretchAttachedToEdge {
                rubberBandAnimation = nil
                stretchScrollForceY = AppKitElasticity.hyperbolicReboundDelta(
                    forElasticDelta: stretchY,
                    coefficient: coeff,
                    viewportLength: viewportLength
                )
                updateDisplayLinkRunningState()
            }

            if deltaX == 0 && deltaY == 0 {
                gestureForwardedToChromium = true
                mayBeginForwardedToChromium = false
                updateInteractionState()
                return false
            }
        }

        if phase == .ended || phase == .cancelled {
            inScrollGesture = false
            activeTrackpadScrollSign = 0
            directDragInitiatedStretch = false
            directDragSameDirectionPullAccum = 0
            let forwardEnd = gestureForwardedToChromium
            gestureForwardedToChromium = false
            if forwardEnd {
                mayBeginForwardedToChromium = false
            }
            cumulativeGestureDelta = .zero
            lastGestureTimestamp = 0

            let targetStretch = activeRefreshTargetStretchY
            if abs(stretchY - targetStretch) > 0.01 || targetStretch != 0 {
                let alreadyRecoilingToTarget = (rubberBandAnimation != nil)
                    && abs((rubberBandAnimation?.targetStretchY ?? .greatestFiniteMagnitude) - targetStretch) < 0.01
                    && ((stretchY < 0 && (rubberBandAnimation?.initialScrollVelocityY ?? 0) >= 0)
                        || (stretchY > 0 && (rubberBandAnimation?.initialScrollVelocityY ?? 0) <= 0))
                if !alreadyRecoilingToTarget {
                    startRubberBandAnimation(
                        initialScrollVelocityY: 0,
                        initialStretchY: stretchY,
                        targetStretchY: targetStretch,
                        now: ts
                    )
                }
            } else {
                stretchScrollForceY = 0
                setStretchY(0)
                if case .pullingDirect = refreshState { refreshState = .hidden }
                if case .pullingMomentum = refreshState { refreshState = .hidden }
            }
            updateSpinnerPresentation(now: ts)
            updateDisplayLinkRunningState()
            updateInteractionState()
            return forwardEnd ? false : (isOverscrolling || isAnimatingRubberBand)
        }

        if phase == .stationary {
            return gestureForwardedToChromium ? false : isOverscrolling
        }

        inScrollGesture = true
        let scrollDX = -deltaX
        let scrollDY = -deltaY
        let attached = isStretchAttachedToEdge
        let opposesStretch = attached && ((stretchY < -0.0001 && scrollDY > 0) || (stretchY > 0.0001 && scrollDY < 0))
        let canScrollInOpposingDirection = metrics.isVerticallyScrollable || !canStretchInScrollDirection(scrollDY)
        let ignoreSubThresholdSameDirPull = !opposesStretch && !directDragInitiatedStretch
            && (directDragSameDirectionPullAccum + abs(scrollDY)) < 4.0 && abs(stretchY) > 1.0
        if attached && rubberBandAnimation != nil && (!opposesStretch || directDragInitiatedStretch || !canScrollInOpposingDirection) && !ignoreSubThresholdSameDirPull {
            rubberBandAnimation = nil
            stretchScrollForceY = AppKitElasticity.hyperbolicReboundDelta(
                forElasticDelta: stretchY,
                coefficient: coeff,
                viewportLength: viewportLength
            )
            updateDisplayLinkRunningState()
        }

        recordVelocitySample(scrollDeltaY: scrollDY, timestamp: ts)

        let dominantVertical = updatePredominantGestureAxisIsVertical(
            scrollDX: scrollDX,
            scrollDY: scrollDY,
            timestamp: ts
        )
        // Sideways scrolling (carousels, chip bars, wide tables) is never blocked by a vertical overshoot: the
        // page gets the gesture and the overhang recoils in parallel. (It used to be swallowed until the bounce
        // ended — the "can't scroll during overshoot" regression the user had fixed before.)
        if !dominantVertical || (scrollDY == 0 && scrollDX != 0 && !directDragInitiatedStretch) {
            if attached && isOverscrolling && !directDragInitiatedStretch {
                recoilOvershootToZeroIfNeeded(now: ts)
                updateDisplayLinkRunningState()
                updateInteractionState()
            }
            if !gestureForwardedToChromium {
                gestureForwardedToChromium = true
                mayBeginForwardedToChromium = false
                if phase == .changed {
                    needsSynthesizedBeganBeforeForward = true
                }
            }
            return false
        }

        guard scrollDY != 0 else {
            return gestureForwardedToChromium ? false : (attached && isOverscrolling)
        }

        let consumed = applyGestureScrollDeltaY(scrollDY, viewportLength: viewportLength, coefficient: coeff, now: ts)
        if !consumed {
            if !gestureForwardedToChromium {
                gestureForwardedToChromium = true
                mayBeginForwardedToChromium = false
                if phase == .changed {
                    needsSynthesizedBeganBeforeForward = true
                }
            }
        }
        logWheelStepIfEnabled(phase: phase.rawValue, momentumPhase: 0, wheelDY: deltaY)
        updateSpinnerPresentation(now: ts)
        updateDisplayLinkRunningState()
        updateInteractionState()
        return consumed
    }

    @discardableResult
    func handleMomentumEvent(
        momentumPhase: NSEvent.Phase,
        deltaX: CGFloat = 0,
        deltaY: CGFloat,
        timestamp: TimeInterval? = nil
    ) -> Bool {
        residualForwardDeltaY = nil
        let scrollDX = -deltaX

        if MotionPreference.reduced {
            if canStretchInScrollDirection(-deltaY) {
                estimatedScrollY = clampScrollY(estimatedScrollY - deltaY)
            }
            return false
        }

        let ts = timestamp ?? CACurrentMediaTime()

        if ignoredMomentumSign != 0 {
            if momentumPhase == .ended || momentumPhase == .cancelled {
                ignoredMomentumSign = 0
                stalledEdgeHoldSign = 0
                momentumScrollInProgress = false
                activeTrackpadScrollSign = 0
                let forwardEnd = momentumForwardedToChromium
                momentumForwardedToChromium = false
                velocitySamples.removeAll(keepingCapacity: true)
                return !forwardEnd
            }
            let scrollDY = -deltaY
            let sameDirectionOrZero = (ignoredMomentumSign < 0 && scrollDY <= 0.5)
                || (ignoredMomentumSign > 0 && scrollDY >= -0.5)
            let sideways = abs(scrollDX) > abs(scrollDY) && abs(scrollDX) > 0.5
            if sameDirectionOrZero {
                if sideways {
                    // Keep the vertical edge lock intact so diagonal momentum never clears it and
                    // re-pumps the rubber band, while forwarding sideways delta to horizontal scrollers.
                    if !momentumForwardedToChromium {
                        momentumForwardedToChromium = true
                        if momentumPhase == .changed { needsSynthesizedMomentumBeganBeforeForward = true }
                    }
                    return false
                }
                return true
            }
            // Opposing momentum breaks the edge lock immediately so scrolling away from overshoot is never blocked.
            ignoredMomentumSign = 0
            velocitySamples.removeAll(keepingCapacity: true)
            if (metrics.isVerticallyScrollable || !canStretchInScrollDirection(scrollDY)) && !momentumForwardedToChromium {
                momentumForwardedToChromium = true
                needsSynthesizedMomentumBeganBeforeForward = true
            }
        }

        if momentumPhase == .ended || momentumPhase == .cancelled {
            momentumScrollInProgress = false
            activeTrackpadScrollSign = 0
            ignoredMomentumSign = 0
            stalledEdgeHoldSign = 0
            let forwardEnd = momentumForwardedToChromium
            momentumForwardedToChromium = false
            velocitySamples.removeAll(keepingCapacity: true)
            let targetStretch = activeRefreshTargetStretchY
            if abs(stretchY - targetStretch) > 0.01 && !isAnimatingRubberBand {
                startRubberBandAnimation(
                    initialScrollVelocityY: 0,
                    initialStretchY: stretchY,
                    targetStretchY: targetStretch,
                    now: ts
                )
            }
            updateSpinnerPresentation(now: ts)
            updateDisplayLinkRunningState()
            updateInteractionState()
            return forwardEnd ? false : (isOverscrolling || isAnimatingRubberBand)
        }

        if momentumPhase == .began {
            momentumForwardedToChromium = false
            stalledEdgeHoldSign = 0
        }
        momentumScrollInProgress = true
        let scrollDY = -deltaY
        recordVelocitySample(scrollDeltaY: scrollDY, timestamp: ts)
        let scrollVelY = currentScrollVelocityY(fallbackScrollDeltaY: scrollDY)
        warmDisplayLinkIfNearingEdge(scrollDY: scrollDY, velocity: scrollVelY)

        guard scrollDY != 0 else {
            // Sideways momentum (carousel flick) always reaches the page, even mid-bounce.
            if scrollDX != 0 {
                if !momentumForwardedToChromium {
                    momentumForwardedToChromium = true
                    if momentumPhase == .changed { needsSynthesizedMomentumBeganBeforeForward = true }
                }
                return false
            }
            return momentumForwardedToChromium ? false : (isOverscrolling || isAnimatingRubberBand)
        }

        // 1. Already overhanging at the edge: never block opposing scroll away from the edge;
        //    only consume same-direction tail while still at the edge (never after scrolling away).
        if abs(stretchY) > 0.01 && isStretchAttachedToEdge {
            let opposesStretch = (stretchY < 0 && scrollDY > 0) || (stretchY > 0 && scrollDY < 0)
            if opposesStretch {
                if !metrics.isVerticallyScrollable && canStretchInScrollDirection(scrollDY) {
                    ignoredMomentumSign = scrollDY < 0 ? -1 : 1
                    momentumScrollInProgress = false
                    refreshState = .hidden
                    spinnerView?.render(state: .hidden)
                    if abs(scrollVelY) >= Parameters.minBounceImpactVelocity {
                        startRubberBandAnimation(
                            initialScrollVelocityY: scrollVelY,
                            initialStretchY: stretchY,
                            targetStretchY: 0,
                            now: ts
                        )
                    } else {
                        recoilOvershootToZeroIfNeeded(now: ts)
                    }
                    updateSpinnerPresentation(now: ts)
                    updateDisplayLinkRunningState()
                    updateInteractionState()
                    return true
                }
                recoilOvershootToZeroIfNeeded(now: ts)
                if canStretchInScrollDirection(scrollDY) {
                    estimatedScrollY = clampScrollY(estimatedScrollY + scrollDY)
                }
                if !momentumForwardedToChromium {
                    momentumForwardedToChromium = true
                    if momentumPhase == .changed {
                        needsSynthesizedMomentumBeganBeforeForward = true
                    }
                }
                updateDisplayLinkRunningState()
                updateInteractionState()
                return false
            } else {
                ignoredMomentumSign = stretchY < 0 ? -1 : 1
                momentumScrollInProgress = false
                let targetStretch = activeRefreshTargetStretchY
                let keepExisting: Bool = {
                    guard let existing = rubberBandAnimation else { return false }
                    let sameDirection = (existing.initialScrollVelocityY < 0 && scrollVelY < 0)
                        || (existing.initialScrollVelocityY > 0 && scrollVelY > 0)
                    guard sameDirection else { return false }
                    let elapsed = max(0, ts - existing.startTime)
                    let existingFuture = abs(AppKitElasticity.elasticDelta(
                        initialPosition: existing.initialStretchY - existing.targetStretchY,
                        initialVelocity: -existing.initialScrollVelocityY,
                        elapsedTime: elapsed + 0.050
                    ))
                    let candidateFuture = abs(AppKitElasticity.elasticDelta(
                        initialPosition: stretchY - targetStretch,
                        initialVelocity: -scrollVelY,
                        elapsedTime: 0.050
                    ))
                    return existingFuture >= candidateFuture
                }()
                if !keepExisting {
                    if stretchY < 0 && metrics.isReloadableWebPage, case .hidden = refreshState {
                        refreshState = .pullingMomentum
                    }
                    startRubberBandAnimation(
                        initialScrollVelocityY: scrollVelY,
                        initialStretchY: stretchY,
                        targetStretchY: targetStretch,
                        now: ts
                    )
                }
                updateSpinnerPresentation(now: ts)
                updateDisplayLinkRunningState()
                updateInteractionState()
                return true
            }
        }

        // 1b. Pending momentum edge arrival: keep forwarding full momentum deltas to Chromium until the renderer
        //     actually reports the edge, so virtualized height shifts or estimate drift never strand Chromium shy of
        //     the edge; update impact velocity to the live arrival speed.
        if var held = rubberBandAnimation, held.edgeHoldDeadline != nil {
            let heldSign: CGFloat = held.initialScrollVelocityY < 0 ? -1 : 1
            let eventSign: CGFloat = scrollDY < 0 ? -1 : 1
            if eventSign != heldSign {
                rubberBandAnimation = nil
                if case .pullingMomentum = refreshState {
                    refreshState = .hidden
                    spinnerView?.render(state: .hidden)
                }
            } else if rendererReportsEdge(scrollSign: heldSign) {
                ignoredMomentumSign = heldSign
                momentumScrollInProgress = false
                logWheelStepIfEnabled(phase: 0, momentumPhase: momentumPhase.rawValue, wheelDY: deltaY)
                updateDisplayLinkRunningState()
                updateInteractionState()
                return true
            } else {
                held.initialScrollVelocityY = min(
                    max(scrollVelY, -Parameters.maxMomentumVelocity),
                    Parameters.maxMomentumVelocity
                )
                rubberBandAnimation = held
                estimatedScrollY = clampScrollY(estimatedScrollY + scrollDY)
                noteTrackpadScrollDirection(heldSign, now: ts)
                momentumForwardedToChromium = true
                logWheelStepIfEnabled(phase: 0, momentumPhase: momentumPhase.rawValue, wheelDY: deltaY)
                updateDisplayLinkRunningState()
                updateInteractionState()
                return false
            }
        }

        // 2. In-bounds momentum scrolling toward top or bottom edge.
        if !canStretchInScrollDirection(scrollDY) {
            momentumForwardedToChromium = true
            return false
        }

        let currentScrollSign: CGFloat = scrollDY < 0 ? -1 : 1
        if stalledEdgeHoldSign != 0 {
            if stalledEdgeHoldSign == currentScrollSign {
                estimatedScrollY = clampScrollY(estimatedScrollY + scrollDY)
                noteTrackpadScrollDirection(currentScrollSign, now: ts)
                momentumForwardedToChromium = true
                logWheelStepIfEnabled(phase: 0, momentumPhase: momentumPhase.rawValue, wheelDY: deltaY)
                return false
            }
            stalledEdgeHoldSign = 0
        }

        if scrollDY < 0 {
            if estimatedScrollY <= edgeTolerance {
                let atRendererEdge = rendererReportsEdge(scrollSign: -1)
                estimatedScrollY = 0
                if atRendererEdge {
                    ignoredMomentumSign = -1
                    momentumScrollInProgress = false
                } else {
                    noteTrackpadScrollDirection(-1, now: ts)
                    momentumForwardedToChromium = true
                }
                if abs(scrollVelY) >= Parameters.minBounceImpactVelocity {
                    let keepExisting = (rubberBandAnimation?.initialScrollVelocityY ?? 0) < 0
                        && abs(rubberBandAnimation?.initialScrollVelocityY ?? 0) >= abs(scrollVelY)
                    if !keepExisting {
                        if metrics.isReloadableWebPage, case .hidden = refreshState {
                            refreshState = .pullingMomentum
                        }
                        startRubberBandAnimation(
                            initialScrollVelocityY: scrollVelY,
                            initialStretchY: 0,
                            targetStretchY: activeRefreshTargetStretchY,
                            now: ts,
                            awaitRendererEdge: !atRendererEdge
                        )
                    }
                }
                logWheelStepIfEnabled(phase: 0, momentumPhase: momentumPhase.rawValue, wheelDY: deltaY)
                updateSpinnerPresentation(now: ts)
                updateDisplayLinkRunningState()
                updateInteractionState()
                return atRendererEdge
            }
            if estimatedScrollY + scrollDY < 0 {
                let atRendererEdge = rendererReportsEdge(scrollSign: -1)
                let toEdgeScrollDY = -estimatedScrollY
                estimatedScrollY = 0
                if atRendererEdge {
                    residualForwardDeltaY = -toEdgeScrollDY
                    ignoredMomentumSign = -1
                    momentumScrollInProgress = false
                } else {
                    noteTrackpadScrollDirection(-1, now: ts)
                }
                momentumForwardedToChromium = true
                if abs(scrollVelY) >= Parameters.minBounceImpactVelocity {
                    let keepExisting = (rubberBandAnimation?.initialScrollVelocityY ?? 0) < 0
                        && abs(rubberBandAnimation?.initialScrollVelocityY ?? 0) >= abs(scrollVelY)
                    if !keepExisting {
                        if metrics.isReloadableWebPage, case .hidden = refreshState {
                            refreshState = .pullingMomentum
                        }
                        startRubberBandAnimation(
                            initialScrollVelocityY: scrollVelY,
                            initialStretchY: 0,
                            targetStretchY: activeRefreshTargetStretchY,
                            now: ts,
                            awaitRendererEdge: !atRendererEdge
                        )
                    }
                }
                logWheelStepIfEnabled(phase: 0, momentumPhase: momentumPhase.rawValue, wheelDY: deltaY)
                updateSpinnerPresentation(now: ts)
                updateDisplayLinkRunningState()
                updateInteractionState()
                return false
            }
            estimatedScrollY = clampScrollY(estimatedScrollY + scrollDY)
            noteTrackpadScrollDirection(-1, now: ts)
            momentumForwardedToChromium = true
            logWheelStepIfEnabled(phase: 0, momentumPhase: momentumPhase.rawValue, wheelDY: deltaY)
            return false
        } else {
            let maxY = metrics.maxScrollY
            if estimatedScrollY >= maxY - edgeTolerance {
                let atRendererEdge = rendererReportsEdge(scrollSign: 1)
                estimatedScrollY = maxY
                if atRendererEdge {
                    ignoredMomentumSign = 1
                    momentumScrollInProgress = false
                } else {
                    noteTrackpadScrollDirection(1, now: ts)
                    momentumForwardedToChromium = true
                }
                if abs(scrollVelY) >= Parameters.minBounceImpactVelocity {
                    let keepExisting = (rubberBandAnimation?.initialScrollVelocityY ?? 0) > 0
                        && abs(rubberBandAnimation?.initialScrollVelocityY ?? 0) >= abs(scrollVelY)
                    if !keepExisting {
                        startRubberBandAnimation(
                            initialScrollVelocityY: scrollVelY,
                            initialStretchY: 0,
                            targetStretchY: 0,
                            now: ts,
                            awaitRendererEdge: !atRendererEdge
                        )
                    }
                }
                logWheelStepIfEnabled(phase: 0, momentumPhase: momentumPhase.rawValue, wheelDY: deltaY)
                updateDisplayLinkRunningState()
                updateInteractionState()
                return atRendererEdge
            }
            if estimatedScrollY + scrollDY > maxY {
                let atRendererEdge = rendererReportsEdge(scrollSign: 1)
                let toEdgeScrollDY = maxY - estimatedScrollY
                estimatedScrollY = maxY
                if atRendererEdge {
                    residualForwardDeltaY = -toEdgeScrollDY
                    ignoredMomentumSign = 1
                    momentumScrollInProgress = false
                } else {
                    noteTrackpadScrollDirection(1, now: ts)
                }
                momentumForwardedToChromium = true
                if abs(scrollVelY) >= Parameters.minBounceImpactVelocity {
                    let keepExisting = (rubberBandAnimation?.initialScrollVelocityY ?? 0) > 0
                        && abs(rubberBandAnimation?.initialScrollVelocityY ?? 0) >= abs(scrollVelY)
                    if !keepExisting {
                        startRubberBandAnimation(
                            initialScrollVelocityY: scrollVelY,
                            initialStretchY: 0,
                            targetStretchY: 0,
                            now: ts,
                            awaitRendererEdge: !atRendererEdge
                        )
                    }
                }
                logWheelStepIfEnabled(phase: 0, momentumPhase: momentumPhase.rawValue, wheelDY: deltaY)
                updateDisplayLinkRunningState()
                updateInteractionState()
                return false
            }
            estimatedScrollY = clampScrollY(estimatedScrollY + scrollDY)
            noteTrackpadScrollDirection(1, now: ts)
            momentumForwardedToChromium = true
            logWheelStepIfEnabled(phase: 0, momentumPhase: momentumPhase.rawValue, wheelDY: deltaY)
            return false
        }
    }

    // MARK: - Keyboard `Space` / `Shift+Space` Paging (`KeyboardScrollingAnimator` + Touchpad Spring & Momentum)

    var currentSpaceMomentumChainForTesting: CGFloat { spaceMomentumChain }
    var currentKeyboardVelocityForTesting: CGFloat { keyboardGlide?.currentScrollVelocityY ?? 0 }

    func triggerSpaceScroll(
        direction: Int,
        isRepeat: Bool,
        isStartPage: Bool = false,
        isLine: Bool = false,
        timestamp: CFTimeInterval? = nil
    ) {
        guard direction != 0 else { return }
        let scrollSign: CGFloat = direction < 0 ? 1.0 : -1.0 // +1 = down, -1 = up
        let step = isLine ? Parameters.lineStepDistance : pageStepDistance(isStartPage: isStartPage)
        guard step > 0 else { return }

        if MotionPreference.reduced {
            cancelKeyboardGlide(emitEnded: true)
            let wheelStep = -scrollSign * step
            onSyntheticScroll?(0, .began)
            onSyntheticScroll?(wheelStep, .changed)
            onSyntheticScroll?(0, .ended)
            if !isStartPage {
                estimatedScrollY = clampScrollY(estimatedScrollY + scrollSign * step)
            }
            return
        }

        let pinnedAtTop = !isStartPage && scrollSign < 0 && estimatedScrollY <= 0.5 && !metrics.canInnerScrollUp
        let pinnedAtBottom = !isStartPage && scrollSign > 0 && estimatedScrollY >= metrics.maxScrollY - 0.5 && !metrics.canInnerScrollDown

        // Once Space hits a top/bottom edge, stop same-direction key-repeat so holding Space never keeps
        // re-bouncing at the boundary — but never block scrolling AWAY from an overshoot in the opposite direction.
        if isRepeat {
            let bouncingSameWay = (scrollSign < 0 && (stretchY < -0.01 || (rubberBandAnimation?.initialScrollVelocityY ?? 0) < 0))
                || (scrollSign > 0 && (stretchY > 0.01 || (rubberBandAnimation?.initialScrollVelocityY ?? 0) > 0))
            if spaceRepeatLatchedEdgeSign == scrollSign
                || bouncingSameWay
                || (keyboardGlide == nil && (pinnedAtTop || pinnedAtBottom)) {
                return
            }
        } else if spaceRepeatLatchedEdgeSign != scrollSign {
            spaceRepeatLatchedEdgeSign = 0
        }

        let now = timestamp ?? CACurrentMediaTime()
        let gap = lastSpaceTriggerTime > 0 ? max(0, now - lastSpaceTriggerTime) : .infinity
        let sameDirection = (lastSpaceScrollSign == scrollSign)
        let continuesChain = isRepeat
            && sameDirection
            && (keyboardGlide != nil || isAnimatingRubberBand || gap < Parameters.keyboardMomentumChainWindow)

        // Only holding Space down (`isRepeat == true`) ramps up scrolling momentum.
        // Discrete/repeated Space taps always advance at steady single-page pace without escalating velocity.
        if continuesChain {
            let dtRepeat = min(max(gap.isFinite ? gap : 0.033, 0.016), 0.120)
            spaceMomentumChain = min(
                Parameters.keyboardMaxMomentumChain,
                spaceMomentumChain + CGFloat(dtRepeat) * 2.4
            )
        } else {
            spaceMomentumChain = 0
        }
        lastSpaceTriggerTime = now
        lastSpaceScrollSign = scrollSign

        // Explicit non-repeat tap when already pinned at top/bottom edge: do one clean bounce (unless already
        // bouncing in that direction) and latch edge-repeat suppression so holding from here won't repeat.
        if !isStartPage && keyboardGlide == nil && (pinnedAtTop || pinnedAtBottom) {
            spaceRepeatLatchedEdgeSign = scrollSign
            let alreadyBouncingSameWay = (scrollSign < 0 && stretchY < -0.5) || (scrollSign > 0 && stretchY > 0.5)
            guard !alreadyBouncingSameWay else { return }
            refreshState = .hidden
            spinnerView?.render(state: .hidden)
            let impactSpeed = isLine
                ? min(Parameters.maxMomentumVelocity, max(750.0, step * 10.0))
                : min(Parameters.maxMomentumVelocity, max(1_650.0, step * 2.4))
            startRubberBandAnimation(
                initialScrollVelocityY: scrollSign * impactSpeed,
                initialStretchY: stretchY,
                targetStretchY: 0,
                now: now
            )
            updateDisplayLinkRunningState()
            updateInteractionState()
            return
        }

        if rubberBandAnimation != nil || isOverscrolling {
            rubberBandAnimation = nil
            refreshState = .hidden
            spinnerView?.render(state: .hidden)
            stretchScrollForceY = 0
            setStretchY(0)
        }

        let signedStep = scrollSign * step
        let discretePeakCap = Self.singleTapPeakSpeed(forStep: step)

        if var active = keyboardGlide {
            if active.scrollSign == scrollSign {
                if isRepeat {
                    active.maxSpeedCap = nil
                    let dtRepeat = CGFloat(min(max(gap.isFinite ? gap : 0.033, 0.016), 0.120))
                    let accelGain = 1.0 + 0.70 * spaceMomentumChain + 0.16 * spaceMomentumChain * spaceMomentumChain
                    let targetCruiseSpeed = isLine
                        ? min(Parameters.maxMomentumVelocity, step * (8.0 + 4.5 * spaceMomentumChain))
                        : min(Parameters.maxMomentumVelocity, step * (2.8 + 1.45 * spaceMomentumChain))
                    let holdImpulse = signedStep * dtRepeat * (isLine ? 7.5 : 2.5) * accelGain
                    let minCoastLead = targetCruiseSpeed / 3.8
                    let maxHoldLead = isLine
                        ? max(minCoastLead, step * (3.0 + 1.8 * spaceMomentumChain))
                        : max(minCoastLead, step * (1.35 + 0.85 * spaceMomentumChain))
                    let advancedMag = max(abs(active.remainingScrollDeltaY + holdImpulse), minCoastLead)
                    active.remainingScrollDeltaY = scrollSign * min(advancedMag, maxHoldLead)

                    if scrollSign * active.currentScrollVelocityY < targetCruiseSpeed {
                        active.currentScrollVelocityY = scrollSign * targetCruiseSpeed
                    }
                    let maxNoBounceSpeed = min(Parameters.maxMomentumVelocity, Parameters.keyboardSpringOmega * abs(active.remainingScrollDeltaY))
                    active.currentScrollVelocityY = scrollSign * min(abs(active.currentScrollVelocityY), maxNoBounceSpeed)
                } else {
                    active.maxSpeedCap = discretePeakCap
                    let maxQueued = step * (isLine ? 12.0 : Parameters.keyboardMaxQueuedPages)
                    let combined = active.remainingScrollDeltaY + signedStep
                    active.remainingScrollDeltaY = scrollSign * min(abs(combined), maxQueued)

                    let baseSpeed = abs(signedStep) * Parameters.keyboardLaunchVelocityFactor
                    let maxNoBounceSpeed = min(discretePeakCap, Parameters.keyboardSpringOmega * abs(active.remainingScrollDeltaY))
                    let steadySpeed = min(max(abs(active.currentScrollVelocityY), baseSpeed), maxNoBounceSpeed)
                    active.currentScrollVelocityY = scrollSign * steadySpeed
                }
            } else {
                // Reversing direction mid-glide resets momentum and smoothly redirects in one continuous stream.
                active.scrollSign = scrollSign
                active.maxSpeedCap = isRepeat ? nil : discretePeakCap
                active.remainingScrollDeltaY = signedStep
                let maxNoBounceSpeed = min(Parameters.maxMomentumVelocity, Parameters.keyboardSpringOmega * abs(signedStep))
                active.currentScrollVelocityY = scrollSign * min(abs(signedStep) * Parameters.keyboardLaunchVelocityFactor, maxNoBounceSpeed)
                active.peakForwardSpeed = abs(active.currentScrollVelocityY)
            }
            active.isStartPage = isStartPage
            active.peakForwardSpeed = max(active.peakForwardSpeed, abs(active.currentScrollVelocityY))
            keyboardGlide = active
        } else {
            let launchDelta = signedStep
            let maxNoBounceSpeed = min(Parameters.maxMomentumVelocity, Parameters.keyboardSpringOmega * abs(launchDelta))
            let launchVel = min(
                max(
                    signedStep * Parameters.keyboardLaunchVelocityFactor,
                    -maxNoBounceSpeed
                ),
                maxNoBounceSpeed
            )
            keyboardGlide = KeyboardGlideState(
                lastFrameTime: now,
                scrollSign: scrollSign,
                remainingScrollDeltaY: launchDelta,
                currentScrollVelocityY: launchVel,
                peakForwardSpeed: abs(launchVel),
                isStartPage: isStartPage,
                emittedBegan: false,
                maxSpeedCap: isRepeat ? nil : discretePeakCap
            )
        }

        updateDisplayLinkRunningState()
        updateInteractionState()
    }

    /// Analytical peak speed of one single critically-damped Space page step (`zeta = 1.0`).
    private static func singleTapPeakSpeed(forStep step: CGFloat) -> CGFloat {
        let omega = Double(Parameters.keyboardSpringOmega)
        let v0 = Double(step * Parameters.keyboardLaunchVelocityFactor)
        let denom = omega * Double(step) - v0
        guard denom > 1e-3 else { return min(Parameters.maxMomentumVelocity, CGFloat(v0)) }
        let peak = denom * Foundation.exp(v0 / denom - 1.0)
        return min(Parameters.maxMomentumVelocity, CGFloat(max(v0, peak)))
    }

    func pageStepDistance(isStartPage: Bool) -> CGFloat {
        let inset = isStartPage ? 0 : max(0, obscuredTopInset)
        let visibleHeight = max(1.0, effectiveViewportLength - inset)
        return max(1.0, max(visibleHeight * Parameters.pageStepFraction, visibleHeight - Parameters.pageStepOverlap))
    }

    // MARK: - Deterministic 120 Hz Frame Step (`ScrollAnimationRubberBand` + `NSRefreshController`)

    func stepAnimation(at timestamp: CFTimeInterval) {
        // Check Pull-to-Refresh spin completion / safety timeout (`0.40s` min spin, `3.20s` max timeout).
        if case .refreshing(let triggeredAt, let observed) = refreshState {
            let spinElapsed = max(0, timestamp - triggeredAt)
            let finishedNormally = observed && !metrics.isPageLoading && spinElapsed >= Parameters.refreshMinSpinDuration
            let timedOut = spinElapsed >= Parameters.refreshMaxSpinTimeout
            if finishedNormally || timedOut {
                transitionRefreshToDismissing(now: timestamp, triggeredAt: triggeredAt)
            }
        }

        if var held = rubberBandAnimation, let deadline = held.edgeHoldDeadline {
            let sign: CGFloat = held.initialScrollVelocityY < 0 ? -1 : 1
            if rendererReportsEdge(scrollSign: sign) { held.edgeReportedTicks += 1 }
            let reached = held.edgeReportedTicks > Parameters.edgeArrivalPresentTicks
            if reached {
                if abs(held.initialScrollVelocityY) >= Parameters.minBounceImpactVelocity {
                    // First visible bounce frame is one frame into the curve, as with an immediate launch.
                    held.edgeHoldDeadline = nil
                    held.startTime = timestamp - expectedFrameInterval
                    rubberBandAnimation = held
                    ignoredMomentumSign = sign
                    momentumScrollInProgress = false
                    if ScrollDebugLog.isEnabled {
                        ScrollDebugLog.write(String(
                            format: "edgeHold release reached=1 sy=%.1f v0=%.0f held=%.3f",
                            metrics.scrollY, -held.initialScrollVelocityY, timestamp - held.edgeHoldStartedAt
                        ))
                    }
                } else {
                    cancelPendingEdgeHold(reason: "lowVel", timestamp: timestamp, held: held)
                }
            } else if timestamp >= deadline {
                // Never fire a delayed ghost bounce when the renderer never reached the edge or stalled silently.
                cancelPendingEdgeHold(reason: "timeout", timestamp: timestamp, held: held)
            } else {
                rubberBandAnimation = held
            }
        }

        if let rb = rubberBandAnimation, rb.edgeHoldDeadline == nil {
            let elapsed = max(0.0, timestamp - rb.startTime)
            // WebKit `ScrollAnimationRubberBand.mm`:
            // `relativeInitial = initialOverscroll - targetOverscroll`
            // `offset = elasticDeltaForTimeDelta(relativeInitial, -initialVelocity, elapsed) + targetOverscroll`
            let relativeInitial = rb.initialStretchY - rb.targetStretchY
            let relativeStretch = rb.easeFromRest
                ? relativeInitial * (1 + Parameters.refreshDismissOmega * CGFloat(elapsed))
                    * CGFloat(Foundation.exp(-Double(Parameters.refreshDismissOmega) * elapsed))
                : AppKitElasticity.elasticDelta(
                    initialPosition: relativeInitial,
                    initialVelocity: -rb.initialScrollVelocityY,
                    elapsedTime: elapsed
                )
            let nextStretch = relativeStretch + rb.targetStretchY

            let settled = elapsed > Parameters.rubberBandMinElapsedBeforeSettle
                && abs(relativeStretch) < Parameters.rubberBandSettleEpsilon

            if settled {
                rubberBandAnimation = nil
                setStretchY(rb.targetStretchY)
                stretchScrollForceY = AppKitElasticity.hyperbolicReboundDelta(
                    forElasticDelta: rb.targetStretchY,
                    coefficient: AppKitElasticity.defaultHyperbolicCoefficient,
                    viewportLength: effectiveViewportLength
                )
                if rb.targetStretchY == 0 {
                    refreshState = .hidden
                    spinnerView?.render(state: .hidden)
                }
            } else {
                setStretchY(nextStretch)
            }

            if ScrollDebugLog.isEnabled {
                ScrollDebugLog.write(String(
                    format: "anim step t=%.3f v=0 sy=%.1f est=%.1f ov=%.1f",
                    elapsed, metrics.scrollY, estimatedScrollY, currentOverscrollY
                ))
            }
        }

        if var glide = keyboardGlide {
            let rawDt = timestamp - glide.lastFrameTime
            let dt = min(max(rawDt > 0 ? rawDt : (1.0 / 120.0), 1.0 / 240.0), 0.050)
            glide.lastFrameTime = timestamp

            // Exact closed-form critically damped spring-damper step (`e = -remainingScrollDeltaY`, `v = currentScrollVelocityY`):
            // accelerates smoothly like a touchpad flick and settles cleanly to 0 with zero overshoot/bounce.
            let omega = Double(Parameters.keyboardSpringOmega)
            let zeta = Double(Parameters.keyboardSpringZeta)
            let e0 = -Double(glide.remainingScrollDeltaY)
            let v0 = Double(glide.currentScrollVelocityY)
            let e1: Double
            let v1: Double
            if zeta >= 1.0 - 1e-4 {
                let env = Foundation.exp(-omega * dt)
                let c1 = v0 + omega * e0
                e1 = (e0 + c1 * dt) * env
                v1 = (v0 - omega * c1 * dt) * env
            } else {
                let zetaOmega = zeta * omega
                let omegaD = omega * Foundation.sqrt(max(1e-6, 1.0 - zeta * zeta))
                let a = e0
                let b = (v0 + zetaOmega * e0) / omegaD
                let env = Foundation.exp(-zetaOmega * dt)
                let c = Foundation.cos(omegaD * dt)
                let s = Foundation.sin(omegaD * dt)
                e1 = env * (a * c + b * s)
                v1 = env * ((b * omegaD - zetaOmega * a) * c - (a * omegaD + zetaOmega * b) * s)
            }

            var stepScrollDY = CGFloat(e1 - e0)
            var newRemaining = CGFloat(-e1)
            var instantVelY = CGFloat(v1)
            if let cap = glide.maxSpeedCap, abs(instantVelY) > cap {
                let cappedMag = min(abs(glide.remainingScrollDeltaY), cap * CGFloat(dt))
                let sign: CGFloat = glide.remainingScrollDeltaY >= 0 ? 1.0 : -1.0
                stepScrollDY = sign * cappedMag
                newRemaining = glide.remainingScrollDeltaY - stepScrollDY
                instantVelY = sign * min(cap, Parameters.keyboardSpringOmega * abs(newRemaining))
            }
            glide.remainingScrollDeltaY = newRemaining
            glide.currentScrollVelocityY = instantVelY
            if glide.scrollSign * instantVelY > 0 {
                glide.peakForwardSpeed = max(glide.peakForwardSpeed, abs(instantVelY))
            }

            let phase: SyntheticScrollPhase = glide.emittedBegan ? .changed : .began
            glide.emittedBegan = true

            var hitPinnedEdge = false
            if !glide.isStartPage {
                let liveTelemetryMargin = max(48.0, abs(instantVelY) * 0.020)
                if stepScrollDY < 0 && !metrics.canInnerScrollUp && estimatedScrollY + stepScrollDY <= 0 {
                    if glide.hasLiveTelemetry && metrics.scrollY > liveTelemetryMargin {
                        // Virtualized content above expanded or renderer scrollY hasn't caught up yet; keep gliding to real y = 0.
                        estimatedScrollY = max(1.0, metrics.scrollY - max(48.0, abs(instantVelY) * 0.018))
                    } else {
                        stepScrollDY = glide.hasLiveTelemetry ? -max(estimatedScrollY, metrics.scrollY) : -estimatedScrollY
                        estimatedScrollY = 0
                        hitPinnedEdge = (glide.scrollSign < 0)
                    }
                } else if stepScrollDY > 0 && !metrics.canInnerScrollDown && estimatedScrollY + stepScrollDY >= metrics.maxScrollY {
                    if glide.hasLiveTelemetry && (metrics.maxScrollY - metrics.scrollY) > liveTelemetryMargin {
                        estimatedScrollY = min(max(0, metrics.maxScrollY - 1.0), metrics.scrollY + max(48.0, abs(instantVelY) * 0.018))
                    } else {
                        let remainingToMax = glide.hasLiveTelemetry
                            ? max(metrics.maxScrollY - estimatedScrollY, metrics.maxScrollY - metrics.scrollY)
                            : (metrics.maxScrollY - estimatedScrollY)
                        stepScrollDY = remainingToMax
                        estimatedScrollY = metrics.maxScrollY
                        hitPinnedEdge = (glide.scrollSign > 0)
                    }
                } else {
                    estimatedScrollY = clampScrollY(estimatedScrollY + stepScrollDY)
                }
            }

            let settled = abs(glide.remainingScrollDeltaY) <= Parameters.keyboardSettleDistanceEpsilon
                && abs(instantVelY) <= Parameters.keyboardSettleVelocityEpsilon

            if hitPinnedEdge {
                if abs(stepScrollDY) > 0.001 || phase == .began {
                    onSyntheticScroll?(-stepScrollDY, phase)
                }
                onSyntheticScroll?(0, .ended)
                keyboardGlide = nil
                spaceRepeatLatchedEdgeSign = glide.scrollSign
                spaceMomentumChain = 0
                let minEdgeImpact = min(2_200.0, glide.peakForwardSpeed * 0.34)
                let impactSpeed = max(abs(instantVelY), minEdgeImpact)
                if ScrollDebugLog.isEnabled {
                    ScrollDebugLog.write(String(
                        format: "spaceEdge step sign=%.0f v=%.0f sy=%.1f",
                        glide.scrollSign, impactSpeed, metrics.scrollY
                    ))
                }
                if impactSpeed >= Parameters.minBounceImpactVelocity {
                    startRubberBandAnimation(
                        initialScrollVelocityY: glide.scrollSign * impactSpeed,
                        initialStretchY: 0,
                        targetStretchY: 0,
                        now: timestamp
                    )
                }
            } else if settled {
                let finalStep = stepScrollDY + glide.remainingScrollDeltaY
                if !glide.isStartPage {
                    estimatedScrollY = clampScrollY(estimatedScrollY + glide.remainingScrollDeltaY)
                }
                if abs(finalStep) > 0.001 || phase == .began {
                    onSyntheticScroll?(-finalStep, phase)
                }
                onSyntheticScroll?(0, .ended)
                keyboardGlide = nil
            } else {
                onSyntheticScroll?(-stepScrollDY, phase)
                keyboardGlide = glide
            }
        }

        updateSpinnerPresentation(now: timestamp)
        updateDisplayLinkRunningState()
        updateInteractionState()
    }

    // MARK: - Internal Stretch & Refresh Helpers

    private var effectiveViewportLength: CGFloat {
        if metrics.viewportHeight > 1 {
            return max(Parameters.minViewportLength, metrics.viewportHeight)
        }
        if let viewH = targetView?.bounds.height, viewH > 1 {
            return max(Parameters.minViewportLength, viewH)
        }
        return 800.0
    }

    private var activeRefreshTargetStretchY: CGFloat {
        if case .refreshing = refreshState {
            return -Parameters.refreshHoldOffset
        }
        return 0
    }

    private var isRefreshingSpinnerActive: Bool {
        switch refreshState {
        case .refreshing, .dismissing:
            return true
        case .hidden, .pullingDirect, .pullingMomentum:
            return false
        }
    }

    private func clampScrollY(_ value: CGFloat) -> CGFloat {
        min(max(0, value), metrics.maxScrollY)
    }

    private func canStretchInScrollDirection(_ scrollDY: CGFloat) -> Bool {
        if scrollDY < 0 {
            return !metrics.canInnerScrollUp && !gestureLatchedToInnerUp
        }
        if scrollDY > 0 {
            return !metrics.canInnerScrollDown && !gestureLatchedToInnerDown
        }
        return false
    }

    private func clampStretch(_ stretch: CGFloat, viewportLength: CGFloat) -> CGFloat {
        let limit = viewportLength * Parameters.maxStretchFraction
        return min(max(stretch, -limit), limit)
    }

    /// Boundary snap tolerance scaled with pinch-zoom and browser zoom so subpixel visualViewport.height
    /// rounding never leaves the visual viewport ~1–2 screen points shy of the true top or bottom edge.
    private var edgeTolerance: CGFloat {
        max(0.5, metrics.pageScale * metrics.pageZoomFactor * 0.75)
    }

    private func noteTrackpadScrollDirection(_ sign: CGFloat, now: CFTimeInterval) {
        if activeTrackpadScrollSign != sign {
            activeTrackpadScrollSign = sign
            lastTelemetryProgressAt = now
        }
    }

    /// The renderer's last reported root scroll position is at the edge the momentum ran into.
    private func rendererReportsEdge(scrollSign: CGFloat) -> Bool {
        scrollSign < 0
            ? metrics.scrollY <= edgeTolerance
            : metrics.scrollY >= metrics.maxScrollY - edgeTolerance
    }

    private var attachedEdgeTolerance: CGFloat {
        max(1.0, metrics.pageScale * metrics.pageZoomFactor * 1.25)
    }

    /// True only while an active stretch still belongs to the boundary edge (`y == 0` for top,
    /// `y == maxScrollY` for bottom). Once the user scrolls away from the edge while the overhang
    /// is finishing its recoil to 0, the detached visual recoil must never capture mid-page scrolls.
    private var isStretchAttachedToEdge: Bool {
        let tol = attachedEdgeTolerance
        if stretchY < -0.0001 {
            return estimatedScrollY <= tol
        }
        if stretchY > 0.0001 {
            return estimatedScrollY >= metrics.maxScrollY - tol
        }
        return false
    }

    /// Smoothly recoils an existing overshoot back to 0 without blocking opposing scroll.
    private func recoilOvershootToZeroIfNeeded(now: CFTimeInterval) {
        refreshState = .hidden
        spinnerView?.render(state: .hidden)
        let alreadyRecoilingToZero: Bool = {
            guard let rb = rubberBandAnimation, abs(rb.targetStretchY) < 0.01 else { return false }
            return (stretchY < 0 && rb.initialScrollVelocityY >= 0)
                || (stretchY > 0 && rb.initialScrollVelocityY <= 0)
        }()
        if !alreadyRecoilingToZero && abs(stretchY) > 0.01 {
            startRubberBandAnimation(
                initialScrollVelocityY: 0,
                initialStretchY: stretchY,
                targetStretchY: 0,
                now: now
            )
        }
    }

    private func applyGestureScrollDeltaY(
        _ scrollDY: CGFloat,
        viewportLength: CGFloat,
        coefficient: CGFloat,
        now: CFTimeInterval
    ) -> Bool {
        // 1. Already stretched:
        //    - If the overshoot came from a bounce/Space/previous gesture (`!directDragInitiatedStretch`),
        //      NEVER block opposing scroll (e.g. scrolling down during top overshoot): recoil the visual
        //      overhang smoothly to 0 in parallel and forward the scroll straight to Chromium.
        //    - Only unwind 1:1 when the user is still inside the same unbroken pull-down drag.
        if abs(stretchY) > 0.0001 && isStretchAttachedToEdge {
            let opposesStretch = (stretchY < 0 && scrollDY > 0) || (stretchY > 0 && scrollDY < 0)
            if opposesStretch {
                if !directDragInitiatedStretch && (metrics.isVerticallyScrollable || !canStretchInScrollDirection(scrollDY)) {
                    recoilOvershootToZeroIfNeeded(now: now)
                    if canStretchInScrollDirection(scrollDY) {
                        estimatedScrollY = clampScrollY(estimatedScrollY + scrollDY)
                    }
                    if !gestureForwardedToChromium {
                        gestureForwardedToChromium = true
                        mayBeginForwardedToChromium = false
                        needsSynthesizedBeganBeforeForward = true
                    }
                    return false
                }
                if !directDragInitiatedStretch {
                    rubberBandAnimation = nil
                    directDragInitiatedStretch = true
                    directDragSameDirectionPullAccum = 0
                }
                let remainingStretch = stretchY + scrollDY
                let crossedZero = (stretchY < 0 && remainingStretch >= 0) || (stretchY > 0 && remainingStretch <= 0)
                if !crossedZero {
                    stretchScrollForceY = AppKitElasticity.hyperbolicReboundDelta(
                        forElasticDelta: remainingStretch,
                        coefficient: coefficient,
                        viewportLength: viewportLength
                    )
                    setStretchY(remainingStretch)
                    return true
                }

                directDragInitiatedStretch = false
                directDragSameDirectionPullAccum = 0
                refreshState = .hidden
                spinnerView?.render(state: .hidden)
                setStretchY(0)
                stretchScrollForceY = 0

                if !metrics.isVerticallyScrollable && canStretchInScrollDirection(remainingStretch) {
                    directDragInitiatedStretch = true
                    stretchScrollForceY = remainingStretch
                    let rawStretch = AppKitElasticity.hyperbolicElasticDelta(
                        forReboundDelta: stretchScrollForceY,
                        coefficient: coefficient,
                        viewportLength: viewportLength
                    )
                    setStretchY(clampStretch(rawStretch, viewportLength: viewportLength))
                    return true
                }

                guard abs(remainingStretch) > 0.001 else {
                    return true
                }
                residualForwardDeltaY = -remainingStretch
                estimatedScrollY = clampScrollY(estimatedScrollY + remainingStretch)
                if !gestureForwardedToChromium {
                    gestureForwardedToChromium = true
                    needsSynthesizedBeganBeforeForward = true
                }
                return false
            } else {
                if !directDragInitiatedStretch {
                    directDragSameDirectionPullAccum += abs(scrollDY)
                    if directDragSameDirectionPullAccum < 4.0 && abs(stretchY) > 1.0 {
                        // Ignore tiny same-direction touchdown tremors during an existing recoil so they don't arrest recoil or eat opposing swipes.
                        return true
                    }
                    rubberBandAnimation = nil
                    stretchScrollForceY = AppKitElasticity.hyperbolicReboundDelta(
                        forElasticDelta: stretchY,
                        coefficient: coefficient,
                        viewportLength: viewportLength
                    )
                }
                directDragInitiatedStretch = true
                stretchScrollForceY += scrollDY
                let rawStretch = AppKitElasticity.hyperbolicElasticDelta(
                    forReboundDelta: stretchScrollForceY,
                    coefficient: coefficient,
                    viewportLength: viewportLength
                )
                setStretchY(clampStretch(rawStretch, viewportLength: viewportLength))
                evaluateDirectPullToRefresh(now: now)
                return true
            }
        }

        // 2. Not currently stretched: check inner-scroller latch and top/bottom edge boundaries.
        guard canStretchInScrollDirection(scrollDY) else {
            return false
        }

        if scrollDY < 0 {
            if estimatedScrollY <= edgeTolerance {
                estimatedScrollY = 0
                directDragInitiatedStretch = true
                stretchScrollForceY = scrollDY
                let rawStretch = AppKitElasticity.hyperbolicElasticDelta(
                    forReboundDelta: stretchScrollForceY,
                    coefficient: coefficient,
                    viewportLength: viewportLength
                )
                setStretchY(clampStretch(rawStretch, viewportLength: viewportLength))
                evaluateDirectPullToRefresh(now: now)
                return true
            }
            if estimatedScrollY + scrollDY < 0 {
                let toEdgeScrollDY = -estimatedScrollY
                let excessScrollDY = scrollDY - toEdgeScrollDY
                estimatedScrollY = 0
                residualForwardDeltaY = -toEdgeScrollDY
                directDragInitiatedStretch = true
                stretchScrollForceY = excessScrollDY
                let rawStretch = AppKitElasticity.hyperbolicElasticDelta(
                    forReboundDelta: stretchScrollForceY,
                    coefficient: coefficient,
                    viewportLength: viewportLength
                )
                setStretchY(clampStretch(rawStretch, viewportLength: viewportLength))
                evaluateDirectPullToRefresh(now: now)
                return false
            }
            estimatedScrollY = clampScrollY(estimatedScrollY + scrollDY)
            noteTrackpadScrollDirection(-1, now: now)
            return false
        } else {
            let maxY = metrics.maxScrollY
            if estimatedScrollY >= maxY - edgeTolerance {
                estimatedScrollY = maxY
                directDragInitiatedStretch = true
                stretchScrollForceY = scrollDY
                let rawStretch = AppKitElasticity.hyperbolicElasticDelta(
                    forReboundDelta: stretchScrollForceY,
                    coefficient: coefficient,
                    viewportLength: viewportLength
                )
                setStretchY(clampStretch(rawStretch, viewportLength: viewportLength))
                return true
            }
            if estimatedScrollY + scrollDY > maxY {
                let toEdgeScrollDY = maxY - estimatedScrollY
                let excessScrollDY = scrollDY - toEdgeScrollDY
                estimatedScrollY = maxY
                residualForwardDeltaY = -toEdgeScrollDY
                directDragInitiatedStretch = true
                stretchScrollForceY = excessScrollDY
                let rawStretch = AppKitElasticity.hyperbolicElasticDelta(
                    forReboundDelta: stretchScrollForceY,
                    coefficient: coefficient,
                    viewportLength: viewportLength
                )
                setStretchY(clampStretch(rawStretch, viewportLength: viewportLength))
                return false
            }
            estimatedScrollY = clampScrollY(estimatedScrollY + scrollDY)
            noteTrackpadScrollDirection(1, now: now)
            return false
        }
    }

    // MARK: - Pull-to-Refresh (`NSRefreshController` + `PullToRefreshView`)

    private func evaluateDirectPullToRefresh(now: CFTimeInterval) {
        guard metrics.isReloadableWebPage, stretchY < 0 else { return }
        switch refreshState {
        case .hidden, .pullingMomentum:
            if gestureBeganAtTop {
                refreshState = .pullingDirect
            } else {
                return
            }
        case .pullingDirect:
            break
        case .refreshing, .dismissing:
            return
        }

        if currentOverscrollY >= Parameters.refreshTriggerOffset {
            refreshState = .refreshing(triggeredAt: now, pageLoadObserved: false)
            onTriggerRefresh?()
        }
    }

    private func transitionRefreshToDismissing(now: CFTimeInterval, triggeredAt: CFTimeInterval) {
        refreshState = .dismissing(triggeredAt: triggeredAt)
        if !inScrollGesture {
            startRubberBandAnimation(
                initialScrollVelocityY: 0,
                initialStretchY: stretchY,
                targetStretchY: 0,
                now: now,
                easeFromRest: true
            )
        }
        updateDisplayLinkRunningState()
    }

    private func updateSpinnerPresentation(now: CFTimeInterval) {
        guard let spinner = spinnerView else { return }
        let y = currentOverscrollY

        switch refreshState {
        case .hidden:
            spinner.render(state: .hidden)

        case .pullingDirect:
            if y <= Parameters.refreshRevealOffset {
                spinner.render(state: .hidden)
            } else {
                let progress = (y - Parameters.refreshRevealOffset)
                    / (Parameters.refreshTriggerOffset - Parameters.refreshRevealOffset)
                let opacity = (y - Parameters.refreshRevealOffset)
                    / (Parameters.refreshFullOpacityOffset - Parameters.refreshRevealOffset)
                spinner.render(state: .pulling(progress: progress, opacity: opacity))
            }

        case .pullingMomentum:
            if y <= Parameters.refreshRevealOffset {
                spinner.render(state: .hidden)
            } else {
                let progress = (y - Parameters.refreshRevealOffset)
                    / (Parameters.refreshFlingProgressDenominator - Parameters.refreshRevealOffset)
                let opacity = (y - Parameters.refreshRevealOffset)
                    / (Parameters.refreshFullOpacityOffset - Parameters.refreshRevealOffset)
                spinner.render(state: .pulling(progress: progress, opacity: opacity))
            }

        case .refreshing(let triggeredAt, _), .dismissing(let triggeredAt):
            let elapsed = max(0, now - triggeredAt)
            let popScale = refreshPopScale(elapsed: elapsed)
            let frameIdx = Int(floor(elapsed * Parameters.refreshSpinFPS))
            if y <= Parameters.refreshFadeLowOffset {
                spinner.render(state: .hidden)
            } else if y >= Parameters.refreshFadeHighOffset {
                spinner.render(state: .spinning(popScale: popScale, opacity: 1.0, shiftUp: 0.0), spinFrameIndex: frameIdx)
            } else {
                let u = max(0, min(1, (y - Parameters.refreshFadeLowOffset)
                    / (Parameters.refreshFadeHighOffset - Parameters.refreshFadeLowOffset)))
                let smoothOpacity = u * u * (3.0 - 2.0 * u)
                let tuckScale = 0.74 + 0.26 * u
                let shiftUp = (1.0 - u) * 14.0
                spinner.render(
                    state: .spinning(popScale: popScale * tuckScale, opacity: smoothOpacity, shiftUp: shiftUp),
                    spinFrameIndex: frameIdx
                )
            }
        }
    }

    private func refreshPopScale(elapsed: TimeInterval) -> CGFloat {
        if elapsed >= Parameters.refreshPopDuration { return 1.0 }
        let extra = Parameters.refreshPopPeakScale - 1.0
        if elapsed < Parameters.refreshPopPeakTime {
            let u = elapsed / Parameters.refreshPopPeakTime
            return 1.0 + extra * CGFloat(Foundation.sin(u * .pi * 0.5))
        }
        let u = (elapsed - Parameters.refreshPopPeakTime)
            / (Parameters.refreshPopDuration - Parameters.refreshPopPeakTime)
        return 1.0 + extra * CGFloat(0.5 * (1.0 + Foundation.cos(u * .pi)))
    }

    // MARK: - Animation Launch & Layer Translation

    private func startRubberBandAnimation(
        initialScrollVelocityY: CGFloat,
        initialStretchY: CGFloat,
        targetStretchY: CGFloat,
        now: CFTimeInterval = CACurrentMediaTime(),
        easeFromRest: Bool = false,
        awaitRendererEdge: Bool = false
    ) {
        let clampedVel = min(
            max(initialScrollVelocityY, -Parameters.maxMomentumVelocity),
            Parameters.maxMomentumVelocity
        )
        let relStretch = initialStretchY - targetStretchY
        guard abs(relStretch) > 0.01 || abs(clampedVel) >= Parameters.minBounceImpactVelocity else {
            rubberBandAnimation = nil
            setStretchY(targetStretchY)
            stretchScrollForceY = AppKitElasticity.hyperbolicReboundDelta(
                forElasticDelta: targetStretchY,
                coefficient: AppKitElasticity.defaultHyperbolicCoefficient,
                viewportLength: effectiveViewportLength
            )
            updateDisplayLinkRunningState()
            return
        }

        rubberBandAnimation = RubberBandAnimationState(
            startTime: now,
            initialStretchY: initialStretchY,
            initialScrollVelocityY: clampedVel,
            targetStretchY: targetStretchY,
            easeFromRest: easeFromRest && clampedVel == 0
        )
        if awaitRendererEdge, abs(initialStretchY) < 0.01, !rendererReportsEdge(scrollSign: clampedVel < 0 ? -1 : 1) {
            rubberBandAnimation?.edgeHoldStartedAt = now
            rubberBandAnimation?.edgeHoldDeadline = now + Parameters.edgeArrivalSilentHold
            rubberBandAnimation?.edgeHoldMaxDeadline = now + Parameters.edgeArrivalMaxTotalHold
        }
        // A paused display link resumes a frame or two late, which held the page still for those frames
        // right as it hit the edge. Put the first bounce frame into this transaction instead.
        if keyboardGlide == nil, rubberBandAnimation?.edgeHoldDeadline == nil, displayLink?.isPaused ?? true {
            stepAnimation(at: now + expectedFrameInterval)
        }

        if ScrollDebugLog.isEnabled && abs(clampedVel) > 0 {
            let peakStretch = AppKitElasticity.elasticDelta(
                initialPosition: relStretch,
                initialVelocity: -clampedVel,
                elapsedTime: 0.080
            ) + targetStretchY
            let edge = (clampedVel < 0 || initialStretchY < 0) ? "top" : "bottom"
            ScrollDebugLog.write(String(
                format: "rubberBand criticallyDamped edge=%@ sy=%.1f est=%.1f v0=%.0f peak=%.1f ov=%.1f",
                edge, metrics.scrollY, estimatedScrollY, -clampedVel, -peakStretch, currentOverscrollY
            ))
        }

        updateDisplayLinkRunningState()
    }

    private func cancelPendingEdgeHold(reason: String, timestamp: CFTimeInterval, held: RubberBandAnimationState) {
        if reason == "timeout" {
            stalledEdgeHoldSign = held.initialScrollVelocityY < 0 ? -1 : 1
        }
        if ScrollDebugLog.isEnabled {
            ScrollDebugLog.write(String(
                format: "edgeHold cancel reason=%@ sy=%.1f est=%.1f held=%.3f",
                reason, metrics.scrollY, estimatedScrollY, timestamp - held.edgeHoldStartedAt
            ))
        }
        rubberBandAnimation = nil
        if case .pullingMomentum = refreshState {
            refreshState = .hidden
            spinnerView?.render(state: .hidden)
        }
    }

    private func cancelKeyboardGlide(emitEnded: Bool) {
        spaceMomentumChain = 0
        lastSpaceTriggerTime = 0
        lastSpaceScrollSign = 0
        spaceRepeatLatchedEdgeSign = 0
        guard let glide = keyboardGlide else { return }
        keyboardGlide = nil
        if emitEnded && glide.emittedBegan {
            onSyntheticScroll?(0, .ended)
        }
        updateDisplayLinkRunningState()
    }

    private func updatePredominantGestureAxisIsVertical(
        scrollDX: CGFloat,
        scrollDY: CGFloat,
        timestamp: TimeInterval
    ) -> Bool {
        if lastGestureTimestamp > 0 {
            let dt = max(0, timestamp - lastGestureTimestamp)
            let decay = CGFloat(Foundation.exp(-dt / Parameters.axisLockDecayTimeConstant))
            cumulativeGestureDelta.x *= decay
            cumulativeGestureDelta.y *= decay
        }
        lastGestureTimestamp = timestamp
        cumulativeGestureDelta.x += abs(scrollDX)
        cumulativeGestureDelta.y += abs(scrollDY)
        return cumulativeGestureDelta.y >= cumulativeGestureDelta.x
    }

    private func recordVelocitySample(scrollDeltaY: CGFloat, timestamp: TimeInterval) {
        if let last = velocitySamples.last {
            let gap = timestamp - last.timestamp
            if gap >= Parameters.velocityZeroingTimeout || gap < -0.001 {
                velocitySamples.removeAll(keepingCapacity: true)
            }
        }
        velocitySamples.append(VelocitySample(timestamp: timestamp, scrollDeltaY: scrollDeltaY))
        let cutoff = timestamp - Parameters.velocityWindowDuration
        while velocitySamples.count > 2, let first = velocitySamples.first, first.timestamp < cutoff {
            velocitySamples.removeFirst()
        }
    }

    private func currentScrollVelocityY(fallbackScrollDeltaY: CGFloat) -> CGFloat {
        guard let last = velocitySamples.last else {
            return fallbackScrollDeltaY / CGFloat(Parameters.minVelocitySampleDuration)
        }
        if velocitySamples.count >= 2, let first = velocitySamples.first {
            let span = last.timestamp - first.timestamp
            if span > 0 {
                var sumDelta: CGFloat = 0
                for idx in 1..<velocitySamples.count {
                    sumDelta += velocitySamples[idx].scrollDeltaY
                }
                let effectiveSpan = max(span, Parameters.minVelocitySampleDuration * Double(velocitySamples.count - 1))
                return sumDelta / CGFloat(effectiveSpan)
            }
        }
        return fallbackScrollDeltaY / CGFloat(Parameters.minVelocitySampleDuration)
    }

    private func setStretchY(_ newStretchY: CGFloat) {
        let sanitized = newStretchY.isFinite ? newStretchY : 0
        guard abs(sanitized - stretchY) > 0.0001 || (sanitized == 0 && stretchY != 0) else { return }
        stretchY = sanitized
        applyLayerTranslation()
    }

    private func applyLayerTranslation() {
        guard let tv = targetView else { return }
        if tv.layer == nil { tv.wantsLayer = true }
        guard let layer = tv.layer else { return }

        let offset = currentOverscrollY
        // Positive `offset` = top overscroll -> move `webContentHost` DOWN on screen.
        // In AppKit non-flipped coordinates (`contentStageView.isFlipped == false`), `-Y` is DOWN and `+Y` is UP!
        let sign: CGFloat = (tv.superview?.isFlipped == true) ? 1.0 : -1.0

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        if abs(offset) < 0.01 {
            layer.transform = CATransform3DIdentity
        } else {
            layer.transform = CATransform3DMakeTranslation(0, sign * offset, 0)
        }
        CATransaction.commit()
        onOverscrollChanged?(offset)
    }

    private func updateInteractionState() {
        let active = isOverscrolling || isAnimatingRubberBand || isAnimatingKeyboardScroll || isRefreshingSpinnerActive
        if active != isElasticInteractionActive {
            isElasticInteractionActive = active
            onElasticInteractionChanged?(active)
        }
    }

    // MARK: - 120 Hz Display Link

    private func updateDisplayLinkRunningState() {
        let needsTick = (rubberBandAnimation != nil) || (keyboardGlide != nil) || isRefreshingSpinnerActive
            || CACurrentMediaTime() < displayLinkWarmUntil
        guard needsTick else {
            displayLink?.isPaused = true
            return
        }
        if displayLink == nil, let view = targetView {
            let link: CADisplayLink = (ScrollDebugLog.isEnabled ? NSScreen.main?.displayLink(target: self, selector: #selector(handleDisplayLinkTick(_:))) : nil)
                ?? view.displayLink(target: self, selector: #selector(handleDisplayLinkTick(_:)))
            link.preferFullRefreshRate()
            link.add(to: .main, forMode: .common)
            link.add(to: .main, forMode: .eventTracking)
            displayLink = link
        }
        displayLink?.isPaused = false
    }

    private var expectedFrameInterval: CFTimeInterval {
        if let link = displayLink, link.duration > 0 { return link.duration }
        let fps = targetView?.window?.screen?.maximumFramesPerSecond ?? 0
        return 1.0 / Double(fps > 0 ? fps : 120)
    }

    private func tearDownDisplayLink() {
        displayLink?.invalidate()
        displayLink = nil
    }

    @objc private func handleDisplayLinkTick(_ link: CADisplayLink) {
        let presentationTime = link.targetTimestamp > link.timestamp ? link.targetTimestamp : link.timestamp
        stepAnimation(at: presentationTime)
        if rubberBandAnimation == nil, keyboardGlide == nil { updateDisplayLinkRunningState() }
    }

    /// A paused display link resumes a frame or two after it is asked to, so a bounce launched from a paused link
    /// lost its first frames. Momentum that can reach an edge within ~120 ms keeps the link ticking instead.
    private func warmDisplayLinkIfNearingEdge(scrollDY: CGFloat, velocity: CGFloat) {
        guard scrollDY != 0, metrics.isVerticallyScrollable else { return }
        let distance = scrollDY < 0 ? estimatedScrollY : metrics.maxScrollY - estimatedScrollY
        guard distance < max(abs(velocity), abs(scrollDY) * 120) * 0.12 else { return }
        displayLinkWarmUntil = CACurrentMediaTime() + 0.15
        if displayLink?.isPaused ?? true { updateDisplayLinkRunningState() }
    }

    private func logWheelStepIfEnabled(phase: UInt, momentumPhase: UInt, wheelDY: CGFloat) {
        guard ScrollDebugLog.isEnabled else { return }
        let vel = currentScrollVelocityY(fallbackScrollDeltaY: -wheelDY)
        ScrollDebugLog.write(String(
            format: "wheel ph=%lu mp=%lu dy=%.1f v=%.0f sy=%.1f est=%.1f max=%.1f ch=%.1f vh=%.1f in=%d,%d ov=%.1f",
            phase, momentumPhase, wheelDY, -vel, metrics.scrollY, estimatedScrollY,
            metrics.maxScrollY, metrics.contentHeight, metrics.viewportHeight,
            metrics.canInnerScrollUp ? 1 : 0, metrics.canInnerScrollDown ? 1 : 0,
            currentOverscrollY
        ))
    }
}
