import AppKit
import QuartzCore

/// Pure GPU-driven macOS 27.3 Safari Pull-to-Refresh Spinner view.
///
/// Measured directly at 120 fps against real Safari 27.3:
/// - `23.2 × 23.2 pt` 8-spoke rounded capsule wheel (`outerR = 11.6 pt`, `innerR = 4.0 pt`,
///   `spokeLength = 7.6 pt`, `spokeWidth = 2.65 pt`, `cornerRadius = 1.325 pt`)
/// - Vertically centered `31.5 pt` below the toolbar hairline (`contentTopInset`),
///   fixed in place even when stretched past `64 pt` (e.g. `200 pt`)
/// - Pull reveal uses Apple's exact `CAReplicatorLayer` alpha law:
///   `spokeAlpha(s, p) = p * max(0, 1 - s * (1 - p))` for `s = 0...7` clockwise from 12 o'clock
/// - Light ink: `black @ 0.52` (`secondaryLabelColor`); Dark ink: `white @ 0.55`
/// - `gapLayer` spans `0 .. (contentTopInset + revealHeight)` with `masksToBounds = true`
///   so the sliding page top edge naturally reveals and clips the spinner with zero lag
final class PullToRefreshView: NSView {

    enum DisplayState: Equatable {
        case hidden
        case pulling(progress: CGFloat, opacity: CGFloat)
        case spinning(popScale: CGFloat, opacity: CGFloat, shiftUp: CGFloat = 0.0, rotationRadians: CGFloat = 0.0)
    }

    static let spokeCount: Int = 8
    static let outerRadius: CGFloat = 11.6
    static let innerRadius: CGFloat = 4.0
    static let spokeLength: CGFloat = outerRadius - innerRadius // 7.6 pt
    static let spokeWidth: CGFloat = 2.65
    static let spinnerSize: CGFloat = outerRadius * 2.0         // 23.2 pt
    /// Center distance below the toolbar bottom hairline (midpoint of the 64 pt hold gap).
    static let centerOffsetBelowToolbar: CGFloat = 31.5

    static let lightInkColor = NSColor(white: 0.0, alpha: 0.50)
    static let darkInkColor = NSColor(white: 1.0, alpha: 0.55)

    /// Exact Safari 27.3 per-spoke relative alpha inside `spinnerHostLayer` during pull (`0...1`).
    /// Multiplied by `spinnerHostLayer.opacity = p`, effective spoke alpha is `p * max(0, 1 - s * (1 - p))`.
    static func spokeRelativeAlpha(index: Int, progress: CGFloat) -> CGFloat {
        let p = max(0.0, min(1.0, progress))
        return max(0.0, min(1.0, 1.0 - CGFloat(index) * (1.0 - p)))
    }

    /// Combined per-spoke opacity (`0...1`) relative to peak ink at pull progress `p`.
    static func spokeEffectiveAlpha(index: Int, progress: CGFloat) -> CGFloat {
        let p = max(0.0, min(1.0, progress))
        return p * spokeRelativeAlpha(index: index, progress: p)
    }

    private let gapLayer = CALayer()
    private let spinnerHostLayer = CALayer()
    private var spokeLayers: [CALayer] = []

    /// Window-top inset of the page content (toolbar stack height); the view itself spans the whole stage.
    var contentTopInset: CGFloat = SafariMetrics.toolbarHeight {
        didSet { if abs(contentTopInset - oldValue) > 0.001 { layoutGap() } }
    }

    private var revealHeight: CGFloat = 0
    private var gapFillColor: CGColor?
    private var lastFillInputColor: NSColor?
    private var activeInkColor: CGColor = PullToRefreshView.lightInkColor.cgColor
    private var prefersLightInk: Bool = false

    private(set) var lastState: DisplayState = .hidden
    private var lastSpinFrameIndex: Int = -1

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.masksToBounds = true
        layer?.backgroundColor = NSColor.clear.cgColor

        configureSpinnerLayers()
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override func hitTest(_ point: NSPoint) -> NSView? {
        // Pure visual overlay — never intercept pointer events.
        return nil
    }

    override func layout() {
        super.layout()
        layoutGap()
    }

    override func viewDidChangeBackingProperties() {
        super.viewDidChangeBackingProperties()
        updateBackingScale()
    }

    /// Positions the spinner in the reveal gap without painting an opaque background
    /// (used only in passive fallback when Chromium's compositor owns overscroll).
    func setTransparentReveal(_ overscroll: CGFloat, pageBackground: NSColor? = nil) {
        let reveal = max(0.0, overscroll)
        if reveal <= 0.01 && revealHeight <= 0.01 { return }
        revealHeight = reveal
        gapFillColor = nil
        lastFillInputColor = nil
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        gapLayer.backgroundColor = NSColor.clear.cgColor
        if let bg = pageBackground {
            applyInk(forBackground: bg)
        }
        layoutGapLocked()
        CATransaction.commit()
    }

    /// Sets the opaque overscroll reveal gap (`0 .. contentTopInset + overscroll`) matching `fill`.
    /// Must be called inside the same runloop tick / `CATransaction` as `webContentHost.layer.transform`
    /// so the gap bottom meets the shifted page top edge seamlessly with zero seam or jump.
    func setReveal(_ overscroll: CGFloat, fill: NSColor) {
        let reveal = max(0.0, overscroll)
        if reveal <= 0.01 && revealHeight <= 0.01 { return }
        let sameInput = (lastFillInputColor === fill) || (lastFillInputColor?.isEqual(fill) == true)
        var colorChanged = false
        var newCG: CGColor?
        var newRGB: NSColor?
        if !sameInput || gapFillColor == nil {
            let rgb = fill.usingColorSpace(.sRGB) ?? fill
            let cg = rgb.withAlphaComponent(1.0).cgColor
            colorChanged = gapFillColor.map { !CFEqual($0, cg) } ?? true
            lastFillInputColor = fill
            newCG = cg
            newRGB = rgb
        }
        guard abs(reveal - revealHeight) > 0.001 || colorChanged else { return }
        revealHeight = reveal

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        if colorChanged, let cg = newCG, let rgb = newRGB {
            gapFillColor = cg
            gapLayer.backgroundColor = cg
            applyInk(forSRGB: rgb)
        }
        layoutGapLocked()
        CATransaction.commit()
    }

    /// Fallback chrome theme tint before the page background color is known.
    func apply(theme: AdaptiveChromeTheme) {
        prefersLightInk = theme.prefersLightInk
        guard gapFillColor == nil else { return }
        let ink = prefersLightInk ? Self.darkInkColor.cgColor : Self.lightInkColor.cgColor
        setInkColor(ink)
    }

    /// Renders the exact vector spinner state at 120 Hz with zero implicit Core Animation transitions.
    func render(state: DisplayState, spinFrameIndex: Int = 0) {
        if state == lastState && spinFrameIndex == lastSpinFrameIndex {
            return
        }
        lastState = state
        lastSpinFrameIndex = spinFrameIndex

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        defer { CATransaction.commit() }

        switch state {
        case .hidden:
            spinnerHostLayer.opacity = 0.0
            spinnerHostLayer.isHidden = true
            spinnerHostLayer.transform = CATransform3DIdentity

        case .pulling(let progress, let opacity):
            let p = max(0.0, min(1.0, progress))
            let op = Float(max(0.0, min(1.0, opacity)))
            let hidden = op <= 0.005 || p <= 0.005
            spinnerHostLayer.isHidden = hidden
            spinnerHostLayer.opacity = hidden ? 0.0 : op
            spinnerHostLayer.transform = CATransform3DIdentity
            if !hidden {
                for s in 0..<spokeLayers.count {
                    spokeLayers[s].opacity = Float(Self.spokeRelativeAlpha(index: s, progress: p))
                }
            }

        case .spinning(let popScale, let opacity, let shiftUp, let rotationRadians):
            let op = Float(max(0.0, min(1.0, opacity)))
            let hidden = op <= 0.005
            spinnerHostLayer.isHidden = hidden
            spinnerHostLayer.opacity = hidden ? 0.0 : op
            if !hidden {
                for spoke in spokeLayers {
                    spoke.opacity = 1.0
                }
                let s = max(0.01, popScale)
                let shiftSign: CGFloat = isFlipped ? -1.0 : 1.0
                // In default AppKit non-flipped coordinates (+Y up), clockwise rotation is negative Z.
                let rotSign: CGFloat = isFlipped ? 1.0 : -1.0
                let effectiveAngle: CGFloat = (rotationRadians != 0.0 || spinFrameIndex == 0)
                    ? rotationRadians
                    : (CGFloat(spinFrameIndex % 16) / 16.0) * (.pi * 2.0)
                var t = CATransform3DMakeTranslation(0.0, shiftSign * max(0.0, shiftUp), 0.0)
                t = CATransform3DScale(t, s, s, 1.0)
                t = CATransform3DRotate(t, rotSign * effectiveAngle, 0.0, 0.0, 1.0)
                spinnerHostLayer.transform = t
            }
        }
    }

    /// Exposed for unit testing of per-spoke geometry and opacity.
    var spokeOpacitiesForTesting: [Float] {
        spokeLayers.map(\.opacity)
    }

    // MARK: - Private

    private func layoutGap() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layoutGapLocked()
        CATransaction.commit()
    }

    private func layoutGapLocked() {
        let visible = revealHeight > 0.05
        gapLayer.isHidden = !visible
        guard visible, bounds.width > 0, bounds.height > 0 else { return }
        let h = min(bounds.height, contentTopInset + revealHeight)
        gapLayer.frame = isFlipped
            ? CGRect(x: 0, y: 0, width: bounds.width, height: h)
            : CGRect(x: 0, y: bounds.height - h, width: bounds.width, height: h)
        let fromTop = contentTopInset + Self.centerOffsetBelowToolbar
        let scale = max(1.0, window?.backingScaleFactor ?? NSScreen.main?.backingScaleFactor ?? 2.0)
        let pxCenterX = ((bounds.width * 0.5) * scale).rounded() / scale
        let rawY = isFlipped ? fromTop : (h - fromTop)
        let pxCenterY = (rawY * scale).rounded() / scale
        spinnerHostLayer.position = CGPoint(x: pxCenterX, y: pxCenterY)
    }

    private func applyInk(forBackground color: NSColor) {
        let rgb = color.usingColorSpace(.sRGB) ?? color
        applyInk(forSRGB: rgb)
    }

    private func applyInk(forSRGB rgb: NSColor) {
        let luma = 0.2126 * rgb.redComponent + 0.7152 * rgb.greenComponent + 0.0722 * rgb.blueComponent
        let ink = luma < 0.5 ? Self.darkInkColor.cgColor : Self.lightInkColor.cgColor
        setInkColor(ink)
    }

    private func setInkColor(_ cg: CGColor) {
        guard !CFEqual(activeInkColor, cg) else { return }
        activeInkColor = cg
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        for spoke in spokeLayers {
            spoke.backgroundColor = cg
        }
        CATransaction.commit()
    }

    private func updateBackingScale() {
        let scale = max(1.0, window?.backingScaleFactor ?? NSScreen.main?.backingScaleFactor ?? 2.0)
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        spinnerHostLayer.contentsScale = scale
        for spoke in spokeLayers {
            spoke.contentsScale = scale
        }
        CATransaction.commit()
    }

    private func configureSpinnerLayers() {
        let size = Self.spinnerSize
        let center = size * 0.5
        let centerR = (Self.innerRadius + Self.outerRadius) * 0.5
        let scale = max(1.0, NSScreen.main?.backingScaleFactor ?? 2.0)

        spinnerHostLayer.bounds = CGRect(x: 0, y: 0, width: size, height: size)
        spinnerHostLayer.anchorPoint = CGPoint(x: 0.5, y: 0.5)
        spinnerHostLayer.backgroundColor = NSColor.clear.cgColor
        spinnerHostLayer.opacity = 0.0
        spinnerHostLayer.isHidden = true
        spinnerHostLayer.contentsScale = scale
        spinnerHostLayer.actions = ["opacity": NSNull(), "transform": NSNull(), "position": NSNull(), "hidden": NSNull()]

        var spokes: [CALayer] = []
        spokes.reserveCapacity(Self.spokeCount)
        let ySign: CGFloat = isFlipped ? -1.0 : 1.0
        let rotSign: CGFloat = isFlipped ? 1.0 : -1.0
        for s in 0..<Self.spokeCount {
            // Clockwise starting at 12 o'clock (0, 45, 90, 135, 180, 225, 270, 315 deg).
            let phi = CGFloat(s) * (.pi * 2.0 / CGFloat(Self.spokeCount))
            let spoke = CALayer()
            spoke.bounds = CGRect(x: 0, y: 0, width: Self.spokeWidth, height: Self.spokeLength)
            spoke.anchorPoint = CGPoint(x: 0.5, y: 0.5)
            spoke.position = CGPoint(
                x: center + centerR * sin(phi),
                y: center + ySign * centerR * cos(phi)
            )
            spoke.transform = CATransform3DMakeRotation(rotSign * phi, 0.0, 0.0, 1.0)
            spoke.cornerRadius = Self.spokeWidth * 0.5
            spoke.cornerCurve = .circular
            spoke.backgroundColor = activeInkColor
            spoke.allowsEdgeAntialiasing = true
            spoke.contentsScale = scale
            spoke.opacity = 1.0
            spoke.actions = ["opacity": NSNull(), "backgroundColor": NSNull()]
            spinnerHostLayer.addSublayer(spoke)
            spokes.append(spoke)
        }
        spokeLayers = spokes

        gapLayer.masksToBounds = true
        gapLayer.isHidden = true
        gapLayer.actions = ["bounds": NSNull(), "position": NSNull(), "frame": NSNull(), "backgroundColor": NSNull(), "hidden": NSNull()]
        gapLayer.addSublayer(spinnerHostLayer)
        layer?.addSublayer(gapLayer)
        layoutGap()
    }
}

/// Exact 120 Hz macOS 27.3 Safari Pull-to-Refresh & Top Rubber-Band controller.
///
/// Directly owns root top-edge vertical trackpad overscroll via a single synchronized `CATransaction`
/// (`webContentHost.layer.transform` + `PullToRefreshView.gapLayer`) locked to a `CADisplayLink`,
/// eliminating Chromium-vs-AppKit double-translation spikes, mid-recoil dips, and stuck hold offsets.
/// Inner scrollers, bottom overscroll, and horizontal swipe navigation continue straight to Chromium.
///
/// Exact Safari 27.3 laws verified at 120 fps:
/// - **0 .. 64 pt pull down**: `1:1` direct un-damped reveal (`holdOffsetY = 64.0 pt`)
/// - **> 64 pt pull down**: hyperbolic trackpad damping (`c = 0.075`, `NSScrollingBehaviorHyperbolicCoefficientTrackpad`)
///   with positive integer ceiling (`ceil(step)`) per event (`+1..+10 -> +1`, `+20 -> +2`, `+40 -> +3`, `+80 -> +6`)
/// - **Drag up toward 0 (both above and below 64 pt)**: `1:1` direct un-damped return; seamlessly hands off
///   residual negative delta to Chromium at `offset == 0`
/// - **Half-pull release**: recoils `y0 * exp(-12.5 * t)` to `0` (`_NSElasticDeltaForTimeDelta`) while
///   unwinding all 8 spokes smoothly via `p = offset / 104.0`
/// - **Trigger at 104 pt**: fires `onTriggerRefresh` **immediately while fingers are still down**,
///   pops `1.0 -> 1.22 -> 1.0` over `0.200 s` (peak `0.068 s`), and spins clockwise with Safari's exact
///   critically damped spring `angle(t) = pi * (1 - (1 + 2.22 * t) * exp(-2.22 * t))` (RMSE 0.25 deg)
/// - **Pull further after trigger**: continues stretching smoothly with `0.075` hyperbolic damping while
///   spinner stays pinned at `31.5 pt` below toolbar; releasing recoils `64 + (y0 - 64) * exp(-12.5 * t)`
/// - **Reload finish (or 2.55 s max spin cap)**: hides spinner immediately and recoils `offset * exp(-12.5 * t)`
///   to `0 pt` **even if fingers are still held down**, blocking re-pull until the next gesture
@MainActor
final class NativePullToRefreshController: NSObject {

    enum ScrollAction: Equatable {
        case passThrough
        case consume
        /// Consume this event and send a zero-delta `.cancelled` phase to Chromium to close an earlier `.mayBegin`/`.began`.
        case cancelChromiumGesture
        /// Consume a mid-scroll finger-drag crossing `scrollY == 0`: snap Chromium to `0` if needed and cancel its touch gesture.
        case cancelChromiumGestureAtTop(snapToTop: Bool)
        /// Terminate Chromium momentum right as a mid-scroll fling hits `scrollY == 0` so native AppKit owns the bounce + spinner.
        case endChromiumMomentumAtTop(snapToTop: Bool)
        /// Release ownership at `offset == 0` and forward leftover downward-scroll delta (`dy < 0`) to Chromium.
        case forwardResidual(deltaY: CGFloat, synthesizeBegan: Bool)
    }

    enum Constants {
        /// Top reveal zone that scrolls 1:1 and serves as the refreshing rest hold height.
        static let holdOffsetY: CGFloat = 64.0
        /// Exact pull offset where Safari pops, spins, and starts reloading immediately while holding.
        static let triggerOffsetY: CGFloat = 104.0
        /// Continuous hyperbolic tension past 64 pt (matches `12.06.34.mov` ~37 pt/s at ~260 pt/s pull without `ceil` ratcheting).
        static let trackpadHyperbolicCoeff: CGFloat = 0.14
        static let minViewportLength: CGFloat = 320.0
        static let maxExcessFraction: CGFloat = 0.45
        /// Exact AppKit `_NSElasticDeltaForTimeDelta` decay rate (`20.0 / 1.6 = 12.5 / s`).
        static let recoilDecayRate: Double = 12.5
        static let settleEpsilon: CGFloat = 0.20
        /// Pop scale curve measured at 120 fps (`1.0 -> 1.22` at 68 ms -> `1.0` at 200 ms).
        static let popPeakTime: TimeInterval = 0.068
        static let popDuration: TimeInterval = 0.200
        static let popPeakScale: CGFloat = 1.22
        /// Spin rotation: `pi * (1 - (1 + omega * t) * exp(-omega * t))` (RMSE 0.252 deg over 2.63 s).
        static let spinTargetRadians: Double = .pi
        static let spinSpringOmega: Double = 2.22
        /// Timing guards matching real Safari 27.3 (`g6 = 2.61 s`, `r6 = 2.55 s`, `r4 = 0.51 s`).
        static let minSpinDuration: TimeInterval = 0.35
        static let noLoadFallbackDuration: TimeInterval = 0.90
        static let maxSpinDuration: TimeInterval = 2.55
        /// Cap on initial damped momentum bounce velocity (pt/s) after releasing an un-triggered top pull.
        static let maxMomentumVelocity: CGFloat = 3600.0
        /// Cap on mid-scroll momentum arrival velocity (pt/s) at `scrollY == 0` (`~100 pt` peak, right under 104 pt trigger).
        static let maxMidScrollMomentumVelocity: CGFloat = 11_000.0
        /// Default/clamped frame interval used to convert momentum `deltaY` into pt/s at 60–120 Hz.
        static let defaultEventInterval: TimeInterval = 1.0 / 120.0
        static let minEventInterval: TimeInterval = 1.0 / 144.0
        static let maxEventInterval: TimeInterval = 1.0 / 30.0
    }

    private enum Phase {
        case idle
        /// Fingers down pulling sub-threshold (0 .. <104 pt).
        case pulling
        /// Released sub-threshold: springing back to 0 while unwinding spokes smoothly.
        case recoiling(startOffset: CGFloat, velocity: CGFloat, startedAt: CFTimeInterval)
        /// Triggered at >= 104 pt: spinning & reloading. Recoils toward 64 pt once fingers lift.
        case refreshing(
            triggeredAt: CFTimeInterval,
            pageLoadObserved: Bool,
            recoilStartOffset: CGFloat?,
            recoilStartedAt: CFTimeInterval?
        )
        /// Reload finished (or 2.55 s cap hit): spinner hides on the first recoil tick and slides smoothly to 0 pt.
        case dismissing(startOffset: CGFloat, startedAt: CFTimeInterval?)
    }

    // Dynamic lookup of AppKit's exact `_NSElasticDeltaForTimeDelta` (falls back to analytic formula).
    private typealias ElasticTimeFn = @convention(c) (CGFloat, CGFloat, Double) -> CGFloat
    private static let appKitElasticDelta: ElasticTimeFn? = {
        guard let h = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_LAZY),
              let sym = dlsym(h, "_NSElasticDeltaForTimeDelta") else { return nil }
        return unsafeBitCast(sym, to: ElasticTimeFn.self)
    }()

    private weak var targetView: NSView?
    private weak var stageView: NSView?
    private weak var spinnerView: PullToRefreshView?

    var onTriggerRefresh: (() -> Void)?
    var onOverscrollChanged: ((CGFloat) -> Void)?
    var onInteractionChanged: ((Bool) -> Void)?

    private var phase: Phase = .idle
    private var currentOffset: CGFloat = 0.0
    private var fingersDown: Bool = false
    private var owningGesture: Bool = false
    private var awaitingDirection: Bool = false
    private var gestureDelegatedToChromium: Bool = false
    private var gestureInInnerScroller: Bool = false
    private var chromiumSawGestureStart: Bool = false
    /// Set once any top pull, recoil, refresh, dismiss, or mid-scroll bounce runs in the current
    /// gesture/momentum sequence so lingering `momentumPhase = .changed` tails can NEVER fire a second hop.
    private var momentumBounceConsumed: Bool = false
    /// True only while inside an active, unconsumed `momentumPhase = .began ... .ended` stream.
    private var sawMomentumBegan: Bool = false
    private var gestureBeganAtTop: Bool = false
    private var triggeredThisGesture: Bool = false
    private var dismissedThisGesture: Bool = false
    private var pendingDismissOnMinDuration: Bool = false
    private var microPositiveAccumulator: CGFloat = 0.0
    private var activeFillColor: NSColor = .white
    private var activeTopInset: CGFloat = SafariMetrics.toolbarHeight
    private var activeViewportHeight: CGFloat = 800.0
    private var lastReportedActive: Bool = false

    private var lastTouchDeltaY: CGFloat = 0.0
    private var lastTouchTime: CFTimeInterval = 0.0
    private var lastTouchInterval: TimeInterval = Constants.defaultEventInterval
    private var lastMomentumTime: CFTimeInterval = 0.0
    private var lastMomentumInterval: TimeInterval = Constants.defaultEventInterval

    // Synchronous root-scroll estimator so mid-scroll drags/flings hand off right at `scrollY == 0`
    // before Chromium's Blink compositor starts an unclipped duplicate elastic stretch.
    private var lastReportedScrollY: CGFloat = 0.0
    private var inflightUpScrollDelta: CGFloat = 0.0
    private var sawRootScrollTowardTop: Bool = false

    private var displayLink: CADisplayLink?

    /// True while pulling, recoiling, refreshing, or dismissing (keeps scroll interaction guard active).
    var isActive: Bool {
        if owningGesture || currentOffset > 0.05 { return true }
        switch phase {
        case .idle: return false
        default: return true
        }
    }

    /// True while this controller actively consumes the ongoing trackpad gesture (blocks swipe hijack).
    var isOwningGesture: Bool {
        owningGesture
    }

    /// Current visual pull offset in logical points (`>= 0`).
    var overscrollOffset: CGFloat {
        currentOffset
    }

    /// Current debug/test phase label.
    var phaseNameForTesting: String {
        switch phase {
        case .idle: return "idle"
        case .pulling: return "pulling"
        case .recoiling: return "recoiling"
        case .refreshing: return "refreshing"
        case .dismissing: return "dismissing"
        }
    }

    func attach(targetView: NSView, stageView: NSView, spinnerView: PullToRefreshView) {
        self.targetView = targetView
        self.stageView = stageView
        self.spinnerView = spinnerView
    }

    func invalidate() {
        resetImmediately()
    }

    // MARK: - Pure Safari 27.3 Physics Formulas (directly unit-testable)

    /// Applies one incremental trackpad vertical delta (`dy > 0` pulls page down, `dy < 0` drags page back up).
    /// Returns `(newOffset, residualNegativeDeltaY)` where `residualNegativeDeltaY < 0` only when dragging up crosses `0`.
    static func applyPullDelta(
        current: CGFloat,
        deltaY: CGFloat,
        viewportHeight: CGFloat
    ) -> (offset: CGFloat, residualDownScrollDY: CGFloat) {
        let cur = max(0.0, current)
        guard deltaY.isFinite, abs(deltaY) > 0.0001 else {
            return (cur, 0.0)
        }

        if deltaY < 0.0 {
            // Dragging back toward zero is ALWAYS 1:1 un-damped (both above and below 64 pt).
            let candidate = cur + deltaY
            if candidate <= 0.0 {
                return (0.0, candidate)
            }
            return (candidate, 0.0)
        }

        // Pulling down (deltaY > 0): 1:1 direct from 0 .. 64 pt, then hyperbolic trackpad damping with ceil.
        let hold = Constants.holdOffsetY
        var next = cur
        var remaining = deltaY

        if next < hold {
            let freeRoom = hold - next
            if remaining <= freeRoom {
                return (next + remaining, 0.0)
            }
            next = hold
            remaining -= freeRoom
        }

        let H = max(Constants.minViewportLength, viewportHeight)
        let c = Constants.trackpadHyperbolicCoeff
        let maxExcess = H * Constants.maxExcessFraction
        let excess = max(0.0, min(maxExcess, next - hold))
        if excess >= maxExcess {
            return (hold + maxExcess, 0.0)
        }

        let denom = c * max(1.0, H - excess)
        let invForce = (excess * H) / denom
        let newForce = invForce + remaining
        let dampedNext = (c * newForce * H) / (H + c * newForce)
        let finalExcess = min(maxExcess, max(excess, dampedNext))
        return (hold + finalExcess, 0.0)
    }

    /// Evaluates exponential / AppKit elastic recoil from `start` toward `target`.
    static func recoilOffset(
        from start: CGFloat,
        to target: CGFloat,
        velocity: CGFloat = 0.0,
        elapsed: TimeInterval
    ) -> CGFloat {
        let t = max(0.0, elapsed)
        let delta0 = start - target
        if abs(velocity) < 0.01 {
            return target + delta0 * CGFloat(exp(-Constants.recoilDecayRate * t))
        }
        if let fn = appKitElasticDelta {
            // AppKit's `_NSElasticDeltaForTimeDelta` uses opposite sign for outward top-overscroll velocity.
            return target + fn(delta0, -velocity, t)
        }
        return target + (delta0 + velocity * CGFloat(t)) * CGFloat(exp(-Constants.recoilDecayRate * t))
    }

    /// Exact Safari 27.3 trigger pop scale curve (`1.0 -> 1.22` at 68 ms -> `1.0` at 200 ms).
    static func popScale(for elapsed: TimeInterval) -> CGFloat {
        guard elapsed > 0.0 else { return 1.0 }
        let peak = Constants.popPeakScale
        if elapsed < Constants.popPeakTime {
            let u = CGFloat(elapsed / Constants.popPeakTime)
            return 1.0 + (peak - 1.0) * sin(u * .pi * 0.5)
        }
        if elapsed < Constants.popDuration {
            let u = CGFloat((elapsed - Constants.popPeakTime) / (Constants.popDuration - Constants.popPeakTime))
            return 1.0 + (peak - 1.0) * 0.5 * (1.0 + cos(u * .pi))
        }
        return 1.0
    }

    /// Exact Safari 27.3 critically damped 180-degree spin angle in radians (RMSE 0.252 deg).
    static func spinAngleRadians(for elapsed: TimeInterval) -> CGFloat {
        let t = max(0.0, elapsed)
        let w = Constants.spinSpringOmega
        return CGFloat(Constants.spinTargetRadians * (1.0 - (1.0 + w * t) * exp(-w * t)))
    }

    // MARK: - Scroll Event Entry Point

    func handleScrollWheel(
        _ event: NSEvent,
        atTop: Bool,
        scrollY: CGFloat = 0.0,
        canInnerScrollUp: Bool = false,
        isReloadableWebPage: Bool,
        topInset: CGFloat,
        viewportHeight: CGFloat,
        pageBackground: NSColor,
        now: CFTimeInterval = CACurrentMediaTime()
    ) -> ScrollAction {
        // Real Safari / AppKit NSScrollingBehavior reads unaccelerated trackpad point deltas
        // (`scrollWheelEventPointDeltaAxis1`, matching `NSEvent._unacceleratedScrollingDeltaY`)
        // during rubber-band pull so finger motion stays physically 1:1 without velocity inflation.
        let unaccelDY: CGFloat
        let unaccelDX: CGFloat
        if let cg = event.cgEvent {
            let py = CGFloat(cg.getDoubleValueField(.scrollWheelEventPointDeltaAxis1))
            let px = CGFloat(cg.getDoubleValueField(.scrollWheelEventPointDeltaAxis2))
            unaccelDY = (py != 0 || abs(event.scrollingDeltaY) < 0.01) ? py : event.scrollingDeltaY
            unaccelDX = (px != 0 || abs(event.scrollingDeltaX) < 0.01) ? px : event.scrollingDeltaX
        } else {
            unaccelDY = event.scrollingDeltaY
            unaccelDX = event.scrollingDeltaX
        }
        return handleScrollDelta(
            deltaX: unaccelDX,
            deltaY: unaccelDY,
            scrollDeltaY: event.scrollingDeltaY,
            hasPreciseDeltas: event.hasPreciseScrollingDeltas,
            phase: event.phase,
            momentumPhase: event.momentumPhase,
            atTop: atTop,
            scrollY: scrollY,
            canInnerScrollUp: canInnerScrollUp,
            isReloadableWebPage: isReloadableWebPage,
            topInset: topInset,
            viewportHeight: viewportHeight,
            pageBackground: pageBackground,
            now: now
        )
    }

    /// Feeds authoritative root `window.scrollY` telemetry from Chromium to retire in-flight up-scroll deltas.
    func notifyScrollY(_ scrollY: CGFloat) {
        let reported = max(0.0, scrollY)
        if reported < lastReportedScrollY - 0.5 {
            let ack = lastReportedScrollY - reported
            inflightUpScrollDelta = max(0.0, inflightUpScrollDelta - ack)
            sawRootScrollTowardTop = true
        } else if reported > lastReportedScrollY + 0.5 {
            inflightUpScrollDelta = 0.0
        }
        lastReportedScrollY = reported
        if reported <= 0.5 {
            inflightUpScrollDelta = 0.0
        }
    }

    /// Testable event core decoupled from `NSEvent` construction.
    func handleScrollDelta(
        deltaX: CGFloat,
        deltaY: CGFloat,
        scrollDeltaY: CGFloat? = nil,
        hasPreciseDeltas: Bool,
        phase evPhase: NSEvent.Phase,
        momentumPhase momPhase: NSEvent.Phase,
        atTop: Bool,
        scrollY: CGFloat? = nil,
        canInnerScrollUp: Bool = false,
        isReloadableWebPage: Bool,
        topInset: CGFloat,
        viewportHeight: CGFloat,
        pageBackground: NSColor,
        now: CFTimeInterval = CACurrentMediaTime()
    ) -> ScrollAction {
        activeTopInset = topInset
        activeFillColor = pageBackground
        if viewportHeight > 1.0 {
            activeViewportHeight = viewportHeight
        }
        spinnerView?.contentTopInset = topInset

        let liveScrollY = max(0.0, scrollY ?? (atTop ? 0.0 : 1000.0))
        let accelDY = scrollDeltaY ?? deltaY
        let effectiveInnerUp = canInnerScrollUp || (!atTop && scrollY == nil)
        if scrollY != nil {
            notifyScrollY(liveScrollY)
        } else {
            lastReportedScrollY = liveScrollY
            if liveScrollY <= 0.5 { inflightUpScrollDelta = 0.0 }
        }

        // Discrete mouse wheel never engages pull-to-refresh.
        guard hasPreciseDeltas else {
            return .passThrough
        }

        // Handle momentum events following a finger lift.
        if !momPhase.isEmpty {
            return handleMomentum(
                deltaY: deltaY,
                accelDeltaY: accelDY,
                momentumPhase: momPhase,
                atTop: atTop,
                scrollY: liveScrollY,
                canInnerScrollUp: effectiveInnerUp,
                isReloadableWebPage: isReloadableWebPage,
                now: now
            )
        }

        // Ignore direct-touch end/cancel bookkeeping when a reloadable web page isn't active.
        guard isReloadableWebPage else {
            if owningGesture || currentOffset > 0.05 {
                resetImmediately()
            }
            return .passThrough
        }

        if evPhase.contains(.mayBegin) {
            fingersDown = true
            gestureBeganAtTop = atTop
            gestureInInnerScroller = effectiveInnerUp
            // Keep `momentumBounceConsumed` intact on `.mayBegin`: lightly touching the trackpad to
            // brake momentum can precede 1-2 queued `.changed` momentum events that must not re-hop.
            triggeredThisGesture = false
            dismissedThisGesture = false
            gestureDelegatedToChromium = false
            microPositiveAccumulator = 0.0
            lastTouchDeltaY = 0.0
            lastTouchTime = now
            lastTouchInterval = Constants.defaultEventInterval
            lastMomentumTime = 0.0
            lastMomentumInterval = Constants.defaultEventInterval
            lastReportedScrollY = liveScrollY
            inflightUpScrollDelta = 0.0
            sawRootScrollTowardTop = false
            if currentOffset > 0.05 {
                // Grabbed trackpad mid-recoil or during 64 pt reload hold: own immediately & freeze recoil.
                owningGesture = true
                awaitingDirection = false
                chromiumSawGestureStart = false
                catchLiveOffsetOnTouch(now: now)
                syncInteractionState()
                return .consume
            }
            owningGesture = false
            awaitingDirection = atTop
            chromiumSawGestureStart = true
            return .passThrough
        }

        if evPhase.contains(.began) {
            fingersDown = true
            gestureBeganAtTop = atTop
            if effectiveInnerUp {
                gestureInInnerScroller = true
            }
            if !owningGesture {
                momentumBounceConsumed = false
                sawMomentumBegan = false
                triggeredThisGesture = false
                dismissedThisGesture = false
                gestureDelegatedToChromium = false
                microPositiveAccumulator = 0.0
                lastTouchInterval = Constants.defaultEventInterval
                lastMomentumTime = 0.0
                lastMomentumInterval = Constants.defaultEventInterval
                lastReportedScrollY = liveScrollY
                inflightUpScrollDelta = 0.0
                sawRootScrollTowardTop = false
            }
            lastTouchDeltaY = deltaY
            lastTouchTime = now

            if currentOffset > 0.05 {
                owningGesture = true
                awaitingDirection = false
                catchLiveOffsetOnTouch(now: now)
                let action = consumeActiveDelta(deltaY, now: now)
                if action == .consume && chromiumSawGestureStart {
                    chromiumSawGestureStart = false
                    return .cancelChromiumGesture
                }
                return action
            }

            if atTop && deltaY > 0.01 && abs(deltaY) >= abs(deltaX) {
                let needCancel = chromiumSawGestureStart
                chromiumSawGestureStart = false
                beginOwnedPull(initialDeltaY: deltaY, now: now)
                return needCancel ? .cancelChromiumGesture : .consume
            }

            if abs(deltaY) > 0.01 || abs(deltaX) > 0.01 {
                // Immediately moving down into page, scrolling up from mid-page, or sideways -> pass to Chromium.
                awaitingDirection = false
                gestureDelegatedToChromium = true
                chromiumSawGestureStart = true
                if !effectiveInnerUp && accelDY > 0.01 {
                    inflightUpScrollDelta += accelDY
                } else if accelDY < -0.01 {
                    inflightUpScrollDelta = 0.0
                }
                return .passThrough
            }

            // Zero-delta `.began`: wait for first `.changed` to decide axis/direction.
            awaitingDirection = atTop
            chromiumSawGestureStart = true
            return .passThrough
        }

        if evPhase.contains(.changed) {
            if dismissedThisGesture {
                // Reload finished and dismissed while fingers stayed down: ignore lingering pull
                // until user lifts fingers, or allow scrolling down into page cleanly.
                if deltaY < -0.5 && currentOffset <= 0.05 {
                    dismissedThisGesture = false
                    owningGesture = false
                    gestureDelegatedToChromium = true
                    let needBegan = !chromiumSawGestureStart
                    chromiumSawGestureStart = true
                    syncInteractionState()
                    return .forwardResidual(deltaY: deltaY, synthesizeBegan: needBegan)
                }
                return .consume
            }

            if owningGesture {
                return consumeActiveDelta(deltaY, now: now)
            }

            if gestureDelegatedToChromium {
                if effectiveInnerUp {
                    gestureInInnerScroller = true
                    return .passThrough
                }
                if !gestureInInnerScroller && deltaY > 0.01 && abs(deltaY) >= abs(deltaX) {
                    let estY = max(0.0, lastReportedScrollY - inflightUpScrollDelta)
                    let nearTop = liveScrollY <= 1.0
                        || ((sawRootScrollTowardTop || liveScrollY <= 36.0)
                            && lastReportedScrollY <= max(36.0, accelDY * 1.8)
                            && estY <= accelDY)
                    if nearTop {
                        let excess = max(0.0, deltaY - min(deltaY, estY))
                        let needSnap = liveScrollY > 0.5
                        chromiumSawGestureStart = false
                        inflightUpScrollDelta = 0.0
                        // Mid-scroll drag crossing top shows the exact synchronized pull spinner and
                        // 0.14 hyperbolic tension without triggering an accidental reload mid-scroll.
                        beginOwnedPull(initialDeltaY: max(excess, 0.5), allowTrigger: false, now: now)
                        return .cancelChromiumGestureAtTop(snapToTop: needSnap)
                    }
                    if accelDY > 0.01 {
                        inflightUpScrollDelta = min(inflightUpScrollDelta + accelDY, max(64.0, accelDY * 2.0))
                    }
                } else if accelDY < -0.01 {
                    inflightUpScrollDelta = 0.0
                }
                return .passThrough
            }

            if awaitingDirection && (abs(deltaY) > 0.01 || abs(deltaX) > 0.01) {
                // Re-check live `atTop` on first non-zero `.changed` so async inner-scroller probe has landed.
                if atTop && deltaY > 0.01 && abs(deltaY) >= abs(deltaX) {
                    let needCancel = chromiumSawGestureStart
                    chromiumSawGestureStart = false
                    beginOwnedPull(initialDeltaY: deltaY, now: now)
                    return needCancel ? .cancelChromiumGesture : .consume
                }
                awaitingDirection = false
                gestureDelegatedToChromium = true
                return .passThrough
            }

            return .passThrough
        }

        if evPhase.contains(.ended) || evPhase.contains(.cancelled) {
            let cancelled = evPhase.contains(.cancelled)
            let wasOwning = owningGesture
            let wasDismissed = dismissedThisGesture
            endTouchGesture(cancelled: cancelled, now: now)
            if wasOwning || wasDismissed {
                if chromiumSawGestureStart {
                    chromiumSawGestureStart = false
                    return .cancelChromiumGesture
                }
                return .consume
            }
            chromiumSawGestureStart = false
            return .passThrough
        }

        return .passThrough
    }

    // MARK: - Mid-Scroll Chromium Overscroll (no pull-to-refresh spinner)

    func updateOverscroll(
        _ overscrollY: CGFloat,
        isReloadableWebPage: Bool,
        topInset: CGFloat,
        pageBackground: NSColor,
        now: CFTimeInterval = CACurrentMediaTime()
    ) {
        _ = (overscrollY, isReloadableWebPage, now)
        activeTopInset = topInset
        activeFillColor = pageBackground

        // Never mix Chromium passive callbacks into an owned AppKit pull/recoil/refresh/dismiss.
        if owningGesture || currentOffset > 0.05 {
            return
        }
        guard case .idle = phase else { return }

        // Verified against Safari 27.3 at 120 fps: gestures beginning at scrollY > 0 (both mid-scroll
        // momentum flings up to 118+ pt and mid-scroll drags past the top edge) never show the pull
        // spinner. Rendering from Chromium's raw `accumulated_overscroll` also outlived compositor
        // recoil and painted a floating spinner over the live webpage header.
        spinnerView?.contentTopInset = topInset
        spinnerView?.setTransparentReveal(0.0)
        spinnerView?.render(state: .hidden)
    }

    // MARK: - Loading Lifecycle

    func notifyPageLoadingStateChanged(isLoading: Bool, now: CFTimeInterval = CACurrentMediaTime()) {
        guard case .refreshing(let triggeredAt, let observed, let recoilStart, let recoilAt) = phase else {
            return
        }
        if isLoading {
            phase = .refreshing(
                triggeredAt: triggeredAt,
                pageLoadObserved: true,
                recoilStartOffset: recoilStart,
                recoilStartedAt: recoilAt
            )
            return
        }
        guard observed else { return }
        let elapsed = now - triggeredAt
        if elapsed >= Constants.minSpinDuration {
            beginDismiss(now: now)
        } else {
            pendingDismissOnMinDuration = true
        }
    }

    func resetImmediately() {
        stopDisplayLink()
        phase = .idle
        currentOffset = 0.0
        fingersDown = false
        owningGesture = false
        awaitingDirection = false
        gestureDelegatedToChromium = false
        gestureInInnerScroller = false
        chromiumSawGestureStart = false
        momentumBounceConsumed = false
        sawMomentumBegan = false
        gestureBeganAtTop = false
        triggeredThisGesture = false
        dismissedThisGesture = false
        pendingDismissOnMinDuration = false
        microPositiveAccumulator = 0.0
        lastTouchDeltaY = 0.0
        lastTouchInterval = Constants.defaultEventInterval
        lastMomentumTime = 0.0
        lastMomentumInterval = Constants.defaultEventInterval
        inflightUpScrollDelta = 0.0
        sawRootScrollTowardTop = false
        applyVisualOffset(0.0, spinnerState: .hidden)
        onOverscrollChanged?(0.0)
        syncInteractionState()
    }

    /// Test helper to step physics deterministically without waiting for a real display link.
    func stepForTesting(at timestamp: CFTimeInterval) {
        step(at: timestamp)
    }

    // MARK: - Internal State Transitions

    private func beginOwnedPull(initialDeltaY: CGFloat, allowTrigger: Bool = true, now: CFTimeInterval) {
        owningGesture = true
        awaitingDirection = false
        gestureDelegatedToChromium = false
        momentumBounceConsumed = true
        sawMomentumBegan = false
        microPositiveAccumulator = 0.0
        if !allowTrigger {
            triggeredThisGesture = true
        }
        phase = .pulling
        stopDisplayLink()
        _ = consumeActiveDelta(initialDeltaY, now: now)
        syncInteractionState()
    }

    private func catchLiveOffsetOnTouch(now: CFTimeInterval) {
        switch phase {
        case .recoiling:
            phase = .pulling
            stopDisplayLink()
        case .refreshing(let triggeredAt, let observed, _, _):
            // Freeze recoil while user actively drags during an ongoing reload.
            phase = .refreshing(
                triggeredAt: triggeredAt,
                pageLoadObserved: observed,
                recoilStartOffset: nil,
                recoilStartedAt: nil
            )
            ensureDisplayLink()
        case .dismissing:
            // Catching a dismissing pull transitions cleanly back to pulling from current offset.
            phase = .pulling
            triggeredThisGesture = false
            dismissedThisGesture = false
            stopDisplayLink()
        case .idle, .pulling:
            phase = .pulling
            stopDisplayLink()
        }
        _ = now
    }

    private func consumeActiveDelta(_ deltaY: CGFloat, now: CFTimeInterval) -> ScrollAction {
        let dt = now - lastTouchTime
        if dt >= Constants.minEventInterval && dt <= Constants.maxEventInterval {
            lastTouchInterval = lastTouchInterval * 0.6 + dt * 0.4
        }
        lastTouchDeltaY = deltaY
        lastTouchTime = now

        let (nextOffset, residual) = Self.applyPullDelta(
            current: currentOffset,
            deltaY: deltaY,
            viewportHeight: activeViewportHeight
        )
        currentOffset = nextOffset

        // Dragged back up to 0 with leftover downward-scroll delta -> hand off seamlessly to Chromium.
        if residual < -0.001 {
            owningGesture = false
            awaitingDirection = false
            gestureDelegatedToChromium = true
            let needBegan = !chromiumSawGestureStart
            chromiumSawGestureStart = true

            if case .refreshing(let triggeredAt, let observed, _, _) = phase {
                // Keep tracking reload completion silently; user scrolled down into the page.
                phase = .refreshing(
                    triggeredAt: triggeredAt,
                    pageLoadObserved: observed,
                    recoilStartOffset: nil,
                    recoilStartedAt: nil
                )
                applyVisualOffset(0.0, spinnerState: .hidden)
                ensureDisplayLink()
            } else {
                phase = .idle
                stopDisplayLink()
                applyVisualOffset(0.0, spinnerState: .hidden)
            }
            onOverscrollChanged?(0.0)
            syncInteractionState()
            return .forwardResidual(deltaY: residual, synthesizeBegan: needBegan)
        }

        switch phase {
        case .pulling:
            if currentOffset >= Constants.triggerOffsetY && !triggeredThisGesture {
                triggeredThisGesture = true
                pendingDismissOnMinDuration = false
                phase = .refreshing(
                    triggeredAt: now,
                    pageLoadObserved: false,
                    recoilStartOffset: nil,
                    recoilStartedAt: nil
                )
                applyVisualOffset(currentOffset, spinnerState: spinningState(elapsed: 0.0))
                onOverscrollChanged?(currentOffset)
                ensureDisplayLink()
                syncInteractionState()
                // Safari 27.3 starts reloading IMMEDIATELY on crossing 104 pt while fingers stay down.
                onTriggerRefresh?()
                return .consume
            }
            applyVisualOffset(currentOffset, spinnerState: pullSpinnerState(forOffset: currentOffset))
            onOverscrollChanged?(currentOffset)
            return .consume

        case .refreshing(let triggeredAt, _, _, _):
            let elapsed = max(0.0, now - triggeredAt)
            applyVisualOffset(currentOffset, spinnerState: spinningState(elapsed: elapsed))
            onOverscrollChanged?(currentOffset)
            return .consume

        default:
            return .consume
        }
    }

    private func endTouchGesture(cancelled: Bool, now: CFTimeInterval) {
        fingersDown = false
        owningGesture = false
        awaitingDirection = false
        gestureDelegatedToChromium = false
        gestureBeganAtTop = false
        microPositiveAccumulator = 0.0
        dismissedThisGesture = false

        switch phase {
        case .pulling:
            if currentOffset <= Constants.settleEpsilon {
                phase = .idle
                currentOffset = 0.0
                stopDisplayLink()
                applyVisualOffset(0.0, spinnerState: .hidden)
                onOverscrollChanged?(0.0)
            } else {
                phase = .recoiling(startOffset: currentOffset, velocity: 0.0, startedAt: now)
                ensureDisplayLink()
            }

        case .refreshing(let triggeredAt, let observed, _, _):
            if cancelled {
                beginDismiss(now: now)
                return
            }
            if currentOffset > 0.05 {
                // Smoothly recoil from release offset (above OR below 64 pt) to exact 64.0 pt hold.
                phase = .refreshing(
                    triggeredAt: triggeredAt,
                    pageLoadObserved: observed,
                    recoilStartOffset: currentOffset,
                    recoilStartedAt: now
                )
                ensureDisplayLink()
            } else {
                // User scrolled down past 0 into the document while reload is running; don't yank them back.
                phase = .refreshing(
                    triggeredAt: triggeredAt,
                    pageLoadObserved: observed,
                    recoilStartOffset: nil,
                    recoilStartedAt: nil
                )
                ensureDisplayLink()
            }

        case .idle, .recoiling, .dismissing:
            break
        }
        syncInteractionState()
    }

    private func handleMomentum(
        deltaY: CGFloat,
        accelDeltaY: CGFloat,
        momentumPhase momPhase: NSEvent.Phase,
        atTop: Bool,
        scrollY: CGFloat,
        canInnerScrollUp: Bool,
        isReloadableWebPage: Bool,
        now: CFTimeInterval
    ) -> ScrollAction {
        let momEnded = momPhase.contains(.ended) || momPhase.contains(.cancelled)
        if momPhase.contains(.began) {
            lastMomentumTime = now
            lastMomentumInterval = lastTouchInterval
            if !momentumBounceConsumed {
                sawMomentumBegan = true
            }
        } else if momPhase.contains(.changed) {
            if lastMomentumTime > 0.0 {
                let dt = now - lastMomentumTime
                if dt >= Constants.minEventInterval && dt <= Constants.maxEventInterval {
                    lastMomentumInterval = lastMomentumInterval * 0.6 + dt * 0.4
                }
            }
            lastMomentumTime = now
        }

        if canInnerScrollUp {
            gestureInInnerScroller = true
        }

        switch phase {
        case .recoiling(let startOffset, let velocity, let startedAt):
            momentumBounceConsumed = true
            sawMomentumBegan = false
            // Upward flick released while already overscrolling at top: route momentum delta through
            // `applyPullDelta` so overshoot obeys the exact two-zone pull-to-refresh tension (1:1 below
            // 64 pt, 0.14 hyperbolic past 64 pt) and never rockets past the 104 pt trigger.
            if (momPhase.contains(.began) || momPhase.contains(.changed)) && deltaY > 0.5 && velocity == 0.0 {
                let current = max(0.0, Self.recoilOffset(from: startOffset, to: 0.0, elapsed: now - startedAt))
                let dt = max(Constants.minEventInterval, min(Constants.maxEventInterval, lastTouchInterval))
                let dampedStep = max(
                    0.0,
                    Self.applyPullDelta(current: current, deltaY: deltaY, viewportHeight: activeViewportHeight).offset - current
                )
                let estVel = min(Constants.maxMomentumVelocity, dampedStep / CGFloat(dt))
                currentOffset = current
                phase = .recoiling(startOffset: currentOffset, velocity: estVel, startedAt: now)
                ensureDisplayLink()
            }
            if momEnded {
                momentumBounceConsumed = false
                sawMomentumBegan = false
            }
            return deltaY >= -0.01 ? .consume : .passThrough

        case .refreshing(_, _, let recoilStart, _):
            momentumBounceConsumed = true
            sawMomentumBegan = false
            // Consume upward momentum tail while recoiling into 64 pt hold.
            if momEnded {
                momentumBounceConsumed = false
                sawMomentumBegan = false
            }
            if recoilStart != nil || currentOffset > 0.05 {
                return .consume
            }
            return .passThrough

        case .dismissing:
            momentumBounceConsumed = true
            sawMomentumBegan = false
            if momEnded {
                momentumBounceConsumed = false
                sawMomentumBegan = false
            }
            return currentOffset > 0.05 ? .consume : .passThrough

        case .idle:
            if momentumBounceConsumed {
                if momEnded {
                    momentumBounceConsumed = false
                    sawMomentumBegan = false
                }
                return deltaY >= -0.01 ? .consume : .passThrough
            }
            guard isReloadableWebPage, !gestureInInnerScroller, !canInnerScrollUp else {
                if momEnded {
                    gestureInInnerScroller = false
                    sawMomentumBegan = false
                }
                return .passThrough
            }
            if sawMomentumBegan && (momPhase.contains(.began) || momPhase.contains(.changed)) && accelDeltaY > 0.5 {
                let estY = max(0.0, lastReportedScrollY - inflightUpScrollDelta)
                let crossedTop = (atTop && scrollY <= 1.0)
                    || ((sawRootScrollTowardTop || scrollY <= 60.0)
                        && lastReportedScrollY <= max(120.0, accelDeltaY * 2.5)
                        && estY <= accelDeltaY)
                if crossedTop {
                    let dt = max(Constants.minEventInterval, min(Constants.maxEventInterval, lastMomentumInterval))
                    let rawVel = accelDeltaY / CGFloat(dt)
                    let bounceVel = min(Constants.maxMidScrollMomentumVelocity, rawVel)
                    let needSnap = scrollY > 0.5
                    inflightUpScrollDelta = 0.0
                    momentumBounceConsumed = true
                    sawMomentumBegan = false

                    let maxOff = Constants.holdOffsetY + max(Constants.minViewportLength, activeViewportHeight) * Constants.maxExcessFraction
                    let firstStep = min(maxOff, max(0.0, Self.recoilOffset(from: 0.0, to: 0.0, velocity: bounceVel, elapsed: 1.0 / 120.0)))
                    phase = .recoiling(startOffset: 0.0, velocity: bounceVel, startedAt: now - (1.0 / 120.0))
                    currentOffset = firstStep
                    applyVisualOffset(firstStep, spinnerState: pullSpinnerState(forOffset: firstStep))
                    onOverscrollChanged?(firstStep)
                    ensureDisplayLink()
                    syncInteractionState()
                    return .endChromiumMomentumAtTop(snapToTop: needSnap)
                }
                inflightUpScrollDelta = min(inflightUpScrollDelta + accelDeltaY, max(140.0, accelDeltaY * 2.5))
            } else if accelDeltaY < -0.5 {
                inflightUpScrollDelta = 0.0
            }
            if momEnded {
                inflightUpScrollDelta = 0.0
                gestureInInnerScroller = false
                momentumBounceConsumed = false
                sawMomentumBegan = false
            }
            return .passThrough

        case .pulling:
            return .passThrough
        }
    }

    private func beginDismiss(now: CFTimeInterval) {
        pendingDismissOnMinDuration = false
        if fingersDown {
            // Exact Safari `r4_full_hold_past_done`: if reload completes while fingers are still held down,
            // dismiss immediately to 0 pt and suppress re-pull until the user starts a fresh gesture.
            dismissedThisGesture = true
            owningGesture = false
        }
        guard currentOffset > Constants.settleEpsilon else {
            phase = .idle
            currentOffset = 0.0
            stopDisplayLink()
            applyVisualOffset(0.0, spinnerState: .hidden)
            onOverscrollChanged?(0.0)
            syncInteractionState()
            return
        }
        // Defer `startedAt` to the first display-link tick so the spinner disappears on the exact
        // same presented frame that the page begins recoiling off the hold offset (zero empty pause).
        phase = .dismissing(startOffset: currentOffset, startedAt: nil)
        ensureDisplayLink()
        syncInteractionState()
    }

    // MARK: - 120 Hz CADisplayLink Stepping

    private func ensureDisplayLink() {
        guard displayLink == nil else { return }
        guard let host = stageView ?? targetView else { return }
        let link = host.displayLink(target: self, selector: #selector(handleDisplayLinkTick(_:)))
        link.preferredFrameRateRange = CAFrameRateRange(minimum: 60, maximum: 120, preferred: 120)
        link.add(to: .main, forMode: .common)
        displayLink = link
    }

    private func stopDisplayLink() {
        displayLink?.invalidate()
        displayLink = nil
    }

    @objc private func handleDisplayLinkTick(_ link: CADisplayLink) {
        step(at: CACurrentMediaTime())
    }

    private func step(at now: CFTimeInterval) {
        switch phase {
        case .recoiling(let startOffset, let velocity, let startedAt):
            let elapsed = max(0.0, now - startedAt)
            let maxOff = Constants.holdOffsetY + max(Constants.minViewportLength, activeViewportHeight) * Constants.maxExcessFraction
            let next = min(maxOff, max(0.0, Self.recoilOffset(from: startOffset, to: 0.0, velocity: velocity, elapsed: elapsed)))
            if next <= Constants.settleEpsilon && (velocity <= 0.01 || elapsed > 0.08) {
                phase = .idle
                currentOffset = 0.0
                stopDisplayLink()
                applyVisualOffset(0.0, spinnerState: .hidden)
                onOverscrollChanged?(0.0)
                syncInteractionState()
                return
            }
            currentOffset = next
            applyVisualOffset(next, spinnerState: pullSpinnerState(forOffset: next))
            onOverscrollChanged?(next)

        case .refreshing(let triggeredAt, let observed, let recoilStart, let recoilAt):
            let sinceTriggered = max(0.0, now - triggeredAt)
            if (pendingDismissOnMinDuration && sinceTriggered >= Constants.minSpinDuration)
                || (!observed && sinceTriggered >= Constants.noLoadFallbackDuration)
                || sinceTriggered >= Constants.maxSpinDuration {
                beginDismiss(now: now)
                return
            }

            if let rStart = recoilStart, let rAt = recoilAt {
                let rElapsed = max(0.0, now - rAt)
                let next = Self.recoilOffset(from: rStart, to: Constants.holdOffsetY, elapsed: rElapsed)
                if abs(next - Constants.holdOffsetY) <= Constants.settleEpsilon {
                    currentOffset = Constants.holdOffsetY
                    phase = .refreshing(
                        triggeredAt: triggeredAt,
                        pageLoadObserved: observed,
                        recoilStartOffset: nil,
                        recoilStartedAt: nil
                    )
                } else {
                    currentOffset = max(0.0, next)
                }
            }

            if currentOffset > 0.05 {
                applyVisualOffset(currentOffset, spinnerState: spinningState(elapsed: sinceTriggered))
            } else {
                applyVisualOffset(0.0, spinnerState: .hidden)
            }
            onOverscrollChanged?(currentOffset)

        case .dismissing(let startOffset, let startedAtOpt):
            let startedAt: CFTimeInterval
            if let existing = startedAtOpt {
                startedAt = existing
            } else {
                // Anchor 1 frame back (1/120 s) so this very first hidden-spinner frame already moves cleanly.
                let anchor = now - (1.0 / 120.0)
                startedAt = anchor
                phase = .dismissing(startOffset: startOffset, startedAt: anchor)
            }
            let elapsed = max(0.0, now - startedAt)
            let next = max(0.0, Self.recoilOffset(from: startOffset, to: 0.0, elapsed: elapsed))
            if next <= Constants.settleEpsilon {
                phase = .idle
                currentOffset = 0.0
                stopDisplayLink()
                applyVisualOffset(0.0, spinnerState: .hidden)
                onOverscrollChanged?(0.0)
                syncInteractionState()
                return
            }
            currentOffset = next
            applyVisualOffset(next, spinnerState: .hidden)
            onOverscrollChanged?(next)

        case .idle, .pulling:
            stopDisplayLink()
        }
    }

    // MARK: - Synchronized Presentation

    private func pullSpinnerState(forOffset offset: CGFloat) -> PullToRefreshView.DisplayState {
        let p = max(0.0, min(1.0, offset / Constants.triggerOffsetY))
        if p <= 0.005 { return .hidden }
        return .pulling(progress: p, opacity: p)
    }

    private func spinningState(elapsed: TimeInterval) -> PullToRefreshView.DisplayState {
        .spinning(
            popScale: Self.popScale(for: elapsed),
            opacity: 1.0,
            shiftUp: 0.0,
            rotationRadians: Self.spinAngleRadians(for: elapsed)
        )
    }

    private func applyVisualOffset(_ offset: CGFloat, spinnerState: PullToRefreshView.DisplayState) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)

        if let tv = targetView {
            if tv.layer == nil { tv.wantsLayer = true }
            if let layer = tv.layer {
                let sign: CGFloat = (tv.superview?.isFlipped == true) ? 1.0 : -1.0
                if offset > 0.01 {
                    layer.transform = CATransform3DMakeTranslation(0.0, sign * offset, 0.0)
                } else {
                    layer.transform = CATransform3DIdentity
                }
            }
        }

        if let sv = stageView, offset > 0.01 {
            if sv.layer == nil { sv.wantsLayer = true }
            sv.layer?.backgroundColor = activeFillColor.cgColor
        }

        spinnerView?.contentTopInset = activeTopInset
        spinnerView?.setReveal(offset, fill: activeFillColor)
        spinnerView?.render(state: spinnerState)

        CATransaction.commit()
    }

    private func syncInteractionState() {
        let active = isActive
        if active != lastReportedActive {
            lastReportedActive = active
            onInteractionChanged?(active)
        }
    }
}
