import AppKit
import QuartzCore

/// Native 120Hz two-finger trackpad Back / Forward swipe navigation engine matching macOS Safari:
/// - Swiping right (Back): slides the current page smoothly to the right with a crisp left-edge drop shadow
///   while revealing the previous page's cached snapshot underneath (with subtle parallax & dimming veil).
/// - Swiping left (Forward): slides the next page's cached snapshot smoothly in from the right edge
///   over the current page (which parallax-shifts slightly left with a soft dimming veil).
/// - Commits on >= 30% width progress or fast flick velocity (>= 520 pt/s); otherwise springs smoothly back.
final class SwipeNavigationController: NSObject {
    enum Direction {
        case back    // two fingers swipe right (scrollingDeltaX > 0)
        case forward // two fingers swipe left  (scrollingDeltaX < 0)
    }

    var canGoBack: (() -> Bool)?
    var canGoForward: (() -> Bool)?
    /// Returns true when the active page or inner horizontal scroller (or zoomed visual viewport) can scroll
    /// horizontally in the given swipe direction, so horizontal panning scrolls content instead of swiping history.
    var canScrollHorizontally: ((Direction) -> Bool)?
    /// Returns a cached snapshot payload for the destination page (previous page for `.back`, next page for `.forward`).
    var snapshotForDirection: ((Direction) -> NavigationSnapshotPayload?)?
    /// Supplies the active top toolbar + tab-strip inset so web snapshots register 1:1 with `webContentHost`.
    var topContentInsetProvider: (() -> CGFloat)?
    /// Fill for a destination with no snapshot yet: the live page's background, so a dark site never slides in light.
    var fallbackBackgroundProvider: (() -> NSColor?)?
    /// Invoked once the commit animation reaches 100%.
    var onCommitNavigation: ((Direction) -> Void)?

    private weak var stageView: NSView?
    private weak var targetPageView: NSView?

    private enum State {
        case idle
        case tracking(Direction)
        case animating(Direction, committing: Bool)
    }

    private var state: State = .idle
    private var rawOffsetX: CGFloat = 0.0
    private var velocityX: CGFloat = 0.0
    private var lastEventTime: CFTimeInterval = 0.0
    private var activeDirection: Direction?
    /// When true (web pages), Chromium's compositor horizontal overscroll (`handleCompositorHorizontalOverscroll`)
    /// initiates the swipe so horizontal carousels/inner scrollers never misfire history navigation.
    var useCompositorOverscrollStart: Bool = false
    /// Minimum accumulated horizontal travel (pt) before a back/forward swipe begins.
    static let horizontalStartThreshold: CGFloat = 10.0
    /// Horizontal-to-vertical ratio required to admit a swipe (~24 degrees from horizontal).
    static let horizontalDominanceRatio: CGFloat = 2.2
    /// Early vertical travel (pt) that locks out swipe when the gesture is not strongly horizontal.
    static let verticalLockDistance: CGFloat = 4.0
    /// Absolute vertical travel (pt) in a touch after which swipe is unconditionally locked out.
    static let verticalHardLockDistance: CGFloat = 10.0
    /// Slow-drag progress required to commit navigation.
    static let commitProgressThreshold: CGFloat = 0.35
    /// Flick velocity (pt/s) and minimum progress required to commit on a quick swipe.
    static let flickCommitVelocity: CGFloat = 680.0
    static let flickCommitMinProgress: CGFloat = 0.10

    /// Prevents mid-pan back/forward triggers when a horizontal pan started away from the X boundary
    /// or when the touch already committed to vertical scrolling.
    private var gestureBlockedForCurrentTouch: Bool = false
    private var directTouchActive: Bool = false
    private var accumulatedDeltaX: CGFloat = 0.0
    private var accumulatedAbsY: CGFloat = 0.0

    // Overlay views placed inside `stageView` during an active swipe:
    // For `.back`:
    //   underlayView sits BELOW `targetPageView` showing the previous page snapshot
    //   shadowView tracks the leading edge of `targetPageView`
    // For `.forward`:
    //   forwardSlideView sits ABOVE `targetPageView` showing the next page snapshot sliding in from the right
    private var underlayView: SwipeSnapshotLayerView?
    private var dimVeilView: NSView?
    private var edgeShadowView: SwipeEdgeShadowView?
    private var forwardSlideView: SwipeSnapshotLayerView?
    private var settleTimer: Timer?
    private var activeAnimationID: UUID?

    var isTrackingOrAnimating: Bool {
        if case .idle = state { return false }
        return true
    }

    /// True while a committed trackpad swipe snapshot is still pinned awaiting `finishTransitionRevealIfNeeded`.
    var isHoldingCommittedSnapshot: Bool {
        settleTimer != nil
    }

    func attach(stageView: NSView, targetPageView: NSView) {
        self.stageView = stageView
        self.targetPageView = targetPageView
    }

    /// Re-targets the active foreground view (e.g. `webContentHost` vs `startPageView`).
    func setActiveTargetView(_ view: NSView) {
        if case .idle = state {
            self.targetPageView = view
        }
    }

    /// Dismisses any lingering post-commit snapshot once the real destination page has painted and passed
    /// BrowserCore's Viz compositor barrier (instant 1-frame swap just like Safari so two pages never ghost).
    func finishTransitionRevealIfNeeded(fromBFCache: Bool = false) {
        guard settleTimer != nil else { return }
        SwipeDebugLog.write("finishReveal fromBFCache=\(fromBFCache) under=\(underlayView != nil) fwd=\(forwardSlideView != nil)")
        settleTimer?.invalidate()
        settleTimer = nil
        _ = fromBFCache
        removeOverlays()
    }

    func cancelImmediately() {
        activeAnimationID = nil
        settleTimer?.invalidate()
        settleTimer = nil
        resetTargetTransform()
        removeOverlays()
        state = .idle
        activeDirection = nil
        rawOffsetX = 0
        velocityX = 0
        gestureBlockedForCurrentTouch = false
        accumulatedDeltaX = 0
        accumulatedAbsY = 0
    }

    /// Processes a trackpad `.scrollWheel` event. Returns `true` when consumed by swipe navigation.
    func handleScrollWheel(_ event: NSEvent) -> Bool {
        guard event.hasPreciseScrollingDeltas else { return false }

        // Never start a fresh swipe from momentum events after finger lift
        let isMomentum = event.momentumPhase != []
        let phase = event.phase

        if phase.contains(.began) || phase.contains(.mayBegin) {
            gestureBlockedForCurrentTouch = false
            directTouchActive = true
            accumulatedDeltaX = 0
            accumulatedAbsY = 0
        }
        defer {
            if phase.contains(.ended) || phase.contains(.cancelled) {
                gestureBlockedForCurrentTouch = false
                directTouchActive = false
                accumulatedDeltaX = 0
                accumulatedAbsY = 0
            }
        }

        switch state {
        case .animating(let animDir, let committing):
            if !isMomentum && phase.contains(.began) {
                // Allow seamless rapid Back-Back / interruptible trackpad gestures instead of swallowing a new touch.
                if committing {
                    finalizeCommitImmediately(direction: animDir)
                    removeOverlays()
                } else {
                    cancelImmediately()
                }
                fallthrough
            }
            // Swallow residual momentum from the gesture we just committed/cancelled
            return isMomentum || phase != []

        case .idle:
            if isMomentum || gestureBlockedForCurrentTouch { return false }
            // Direct touch only (`.began` or `.changed` early in touch)
            guard phase.contains(.began) || phase.contains(.changed) else { return false }

            let dx = event.scrollingDeltaX
            let dy = event.scrollingDeltaY
            accumulatedDeltaX += dx
            accumulatedAbsY += abs(dy)

            // Lock out swipe for the rest of this touch once vertical intent is established:
            // catches both steep single-frame vertical motion and steady 120 Hz Y scrolls whose
            // per-frame deltaY is small (~1–2 pt) but accumulates quickly.
            if accumulatedAbsY >= Self.verticalHardLockDistance
                || (accumulatedAbsY >= Self.verticalLockDistance && abs(accumulatedDeltaX) <= accumulatedAbsY * 1.6)
                || (abs(dy) > 2.5 && abs(dy) > abs(dx) * 0.9) {
                gestureBlockedForCurrentTouch = true
                return false
            }

            guard abs(accumulatedDeltaX) >= Self.horizontalStartThreshold,
                  abs(accumulatedDeltaX) > accumulatedAbsY * Self.horizontalDominanceRatio,
                  abs(dx) >= abs(dy) else {
                return false
            }

            // When Chromium's compositor owns horizontal edge detection, let events reach Chromium
            // until `handleCompositorHorizontalOverscroll` confirms unconsumed horizontal root overscroll.
            if useCompositorOverscrollStart { return false }

            let dir: Direction = accumulatedDeltaX > 0 ? .back : .forward
            if canScrollHorizontally?(dir) == true {
                gestureBlockedForCurrentTouch = true
                return false
            }
            if dir == .back && !(canGoBack?() ?? false) {
                gestureBlockedForCurrentTouch = true
                return false
            }
            if dir == .forward && !(canGoForward?() ?? false) {
                gestureBlockedForCurrentTouch = true
                return false
            }

            beginSwipe(direction: dir, initialDeltaX: accumulatedDeltaX, timestamp: event.timestamp)
            return true

        case .tracking(let dir):
            if isMomentum {
                // Finger lifted and momentum started — finalize immediately
                endSwipe(direction: dir)
                return true
            }
            if phase.contains(.ended) || phase.contains(.cancelled) {
                endSwipe(direction: dir)
                return true
            }

            let dx = event.scrollingDeltaX
            let now = event.timestamp
            let dt = max(0.004, now - lastEventTime)
            velocityX = velocityX * 0.55 + (dx / CGFloat(dt)) * 0.45
            lastEventTime = now

            rawOffsetX += dx
            updateVisuals(direction: dir)
            return true
        }
    }

    /// Starts Back/Forward tracking when Chromium's compositor confirms unconsumed horizontal root overscroll.
    func handleCompositorHorizontalOverscroll(accumulatedX: CGFloat, deltaX: CGFloat) {
        guard useCompositorOverscrollStart, directTouchActive, !gestureBlockedForCurrentTouch else { return }
        guard case .idle = state else { return }
        let signal = abs(accumulatedX) >= abs(deltaX) ? accumulatedX : deltaX
        guard abs(signal) >= Self.horizontalStartThreshold else { return }
        guard accumulatedAbsY < Self.verticalHardLockDistance,
              abs(accumulatedDeltaX) >= Self.horizontalStartThreshold,
              abs(accumulatedDeltaX) > accumulatedAbsY * Self.horizontalDominanceRatio,
              signal * accumulatedDeltaX > 0 else {
            return
        }
        let dir: Direction = signal > 0 ? .back : .forward
        if dir == .back && !(canGoBack?() ?? false) {
            gestureBlockedForCurrentTouch = true
            return
        }
        if dir == .forward && !(canGoForward?() ?? false) {
            gestureBlockedForCurrentTouch = true
            return
        }
        beginSwipe(direction: dir, initialDeltaX: signal, timestamp: CACurrentMediaTime())
    }

    private func beginSwipe(direction: Direction, initialDeltaX: CGFloat, timestamp: CFTimeInterval) {
        guard let stage = stageView, let target = targetPageView else { return }
        settleTimer?.invalidate()
        settleTimer = nil
        removeOverlays()

        state = .tracking(direction)
        activeDirection = direction
        rawOffsetX = initialDeltaX
        velocityX = 0
        lastEventTime = timestamp

        target.wantsLayer = true
        let bounds = stage.bounds
        let payload = snapshotForDirection?(direction)
        let topInset = topContentInsetProvider?() ?? SafariMetrics.toolbarHeight
        let fallbackColor = payload == nil ? fallbackBackgroundProvider?() : nil
        SwipeDebugLog.write("begin dir=\(direction) dx=\(initialDeltaX) hasPayload=\(payload != nil) payloadSize=\(payload?.logicalSize ?? .zero) fullBleed=\(payload?.isFullBleedBehindToolbar ?? false) bounds=\(bounds.size)")

        CATransaction.begin()
        CATransaction.setDisableActions(true)

        if direction == .back {
            // Underlay showing previous page snapshot sits directly below `target`
            let under = SwipeSnapshotLayerView(frame: bounds, payload: payload, topContentInset: topInset, fallbackColor: fallbackColor)
            under.autoresizingMask = [.width, .height]
            stage.addSubview(under, positioned: .below, relativeTo: target)
            self.underlayView = under

            // Subtle dimming veil over the revealed previous page. Bake the 0.14 max dim into the backgroundColor
            // and keep `alphaValue` in sync with `layer.opacity` so AppKit's first display pass can never reset
            // `layer.opacity` to 1.0 and flash solid black across the viewport.
            let veil = NSView(frame: bounds)
            veil.autoresizingMask = [.width, .height]
            veil.wantsLayer = true
            veil.alphaValue = 1.0
            veil.layer?.backgroundColor = NSColor.black.withAlphaComponent(0.14).cgColor
            veil.layer?.opacity = 1.0
            stage.addSubview(veil, positioned: .above, relativeTo: under)
            self.dimVeilView = veil

            // Crisp soft drop shadow hugging the left edge of the sliding current page (driven purely by GPU transform)
            let shadowW: CGFloat = 24
            let shadow = SwipeEdgeShadowView(frame: NSRect(x: -shadowW, y: 0, width: shadowW, height: bounds.height))
            shadow.autoresizingMask = [.height]
            shadow.alphaValue = 0.0
            shadow.layer?.opacity = 0.0
            stage.addSubview(shadow, positioned: .above, relativeTo: veil)
            self.edgeShadowView = shadow
        } else {
            // Subtle dimming veil over current page as next page slides in from right.
            let veil = NSView(frame: bounds)
            veil.autoresizingMask = [.width, .height]
            veil.wantsLayer = true
            veil.alphaValue = 0.0
            veil.layer?.backgroundColor = NSColor.black.withAlphaComponent(0.14).cgColor
            veil.layer?.opacity = 0.0
            stage.addSubview(veil, positioned: .above, relativeTo: target)
            self.dimVeilView = veil

            // Next page snapshot sliding in from the right edge
            let slide = SwipeSnapshotLayerView(frame: bounds, payload: payload, topContentInset: topInset, fallbackColor: fallbackColor)
            slide.autoresizingMask = [.width, .height]
            let offscreen = CATransform3DMakeTranslation(bounds.width, 0, 0)
            slide.translationLayer.transform = offscreen
            stage.addSubview(slide, positioned: .above, relativeTo: veil)
            self.forwardSlideView = slide

            // Crisp soft drop shadow hugging the left edge of the incoming next page
            let shadowW: CGFloat = 24
            let shadow = SwipeEdgeShadowView(frame: NSRect(x: -shadowW, y: 0, width: shadowW, height: bounds.height))
            shadow.autoresizingMask = [.height]
            shadow.alphaValue = 0.0
            shadow.layer?.opacity = 0.0
            shadow.translationLayer.transform = offscreen
            stage.addSubview(shadow, positioned: .above, relativeTo: veil)
            self.edgeShadowView = shadow
        }

        updateVisuals(direction: direction)
        CATransaction.commit()
        CATransaction.flush()
    }

    private func updateVisuals(direction: Direction) {
        guard let stage = stageView, let target = targetPageView else { return }
        let width = max(1.0, stage.bounds.width)
        let parallaxDepth = width * 0.22

        CATransaction.begin()
        CATransaction.setDisableActions(true)

        if direction == .back {
            let clamped = max(0.0, min(width, rawOffsetX))
            let progress = clamped / width
            target.layer?.transform = CATransform3DMakeTranslation(clamped, 0, 0)

            let underX = -parallaxDepth * (1.0 - progress)
            underlayView?.translationLayer.transform = CATransform3DMakeTranslation(underX, 0, 0)
            let veilAlpha = 1.0 - progress
            dimVeilView?.alphaValue = veilAlpha
            dimVeilView?.layer?.opacity = Float(veilAlpha)
            edgeShadowView?.translationLayer.transform = CATransform3DMakeTranslation(clamped, 0, 0)
            let shadowAlpha: CGFloat = progress > 0.005 ? 1.0 : 0.0
            edgeShadowView?.alphaValue = shadowAlpha
            edgeShadowView?.layer?.opacity = Float(shadowAlpha)
        } else {
            let clamped = max(0.0, min(width, -rawOffsetX))
            let progress = clamped / width
            let incomingX = width - clamped
            forwardSlideView?.translationLayer.transform = CATransform3DMakeTranslation(incomingX, 0, 0)

            let currentX = -parallaxDepth * progress
            target.layer?.transform = CATransform3DMakeTranslation(currentX, 0, 0)
            dimVeilView?.alphaValue = progress
            dimVeilView?.layer?.opacity = Float(progress)
            edgeShadowView?.translationLayer.transform = CATransform3DMakeTranslation(incomingX, 0, 0)
            let shadowAlpha: CGFloat = progress > 0.005 ? 1.0 : 0.0
            edgeShadowView?.alphaValue = shadowAlpha
            edgeShadowView?.layer?.opacity = Float(shadowAlpha)
        }

        CATransaction.commit()
    }

    private func finalizeCommitImmediately(direction: Direction) {
        SwipeDebugLog.write("finalizeCommit dir=\(direction) under=\(underlayView != nil) fwd=\(forwardSlideView != nil)")

        // Perform overlay z-order promotion AND target transform reset inside ONE atomic CATransaction.
        // Crucially, for `.back`, `underlayView` was added `.below` `target` (`webContentHost`): calling
        // `addSubview(_:positioned:.above, relativeTo:)` on an already-attached subview leaves its CALayer
        // behind Chromium's remote CALayerHost, exposing the old page + blank view swap as soon as `target`
        // resets to x=0. Detach `under`, re-add it fresh above `target` with elevated `zPosition`, and only
        // then reset `target.layer.transform` in the same transaction + flush before triggering navigation.
        CATransaction.begin()
        CATransaction.setDisableActions(true)

        edgeShadowView?.removeFromSuperview()
        edgeShadowView = nil
        dimVeilView?.removeFromSuperview()
        dimVeilView = nil

        if direction == .back, let under = underlayView, let stage = stageView, let target = targetPageView {
            under.removeFromSuperview()
            under.translationLayer.removeAnimation(forKey: "swipeSettle")
            under.translationLayer.transform = CATransform3DIdentity
            under.layer?.zPosition = 100
            stage.addSubview(under, positioned: .above, relativeTo: target)
        } else if direction == .forward, let slide = forwardSlideView {
            slide.translationLayer.removeAnimation(forKey: "swipeSettle")
            slide.translationLayer.transform = CATransform3DIdentity
            slide.layer?.zPosition = 100
        }

        if let targetLayer = targetPageView?.layer {
            targetLayer.removeAnimation(forKey: "swipeSettle")
            targetLayer.transform = CATransform3DIdentity
        }

        CATransaction.commit()
        CATransaction.flush()

        settleTimer?.invalidate()
        settleTimer = Timer.scheduledTimer(withTimeInterval: 0.90, repeats: false) { [weak self] _ in
            SwipeDebugLog.write("settleTimer-timeout dir=\(direction)")
            self?.fadeOutAndCleanup(duration: 0.08)
        }

        state = .idle
        activeDirection = nil
        onCommitNavigation?(direction)
    }

    private func endSwipe(direction: Direction) {
        guard let stage = stageView, let target = targetPageView else {
            cancelImmediately()
            return
        }
        let width = max(1.0, stage.bounds.width)
        let distance = (direction == .back) ? max(0.0, rawOffsetX) : max(0.0, -rawOffsetX)
        let progress = distance / width
        let directedVel = (direction == .back) ? velocityX : -velocityX

        let shouldCommit = (progress >= Self.commitProgressThreshold)
            || (directedVel >= Self.flickCommitVelocity && progress >= Self.flickCommitMinProgress)
        SwipeDebugLog.write("endSwipe dir=\(direction) progress=\(String(format: "%.3f", progress)) vel=\(String(format: "%.0f", directedVel)) commit=\(shouldCommit)")
        state = .animating(direction, committing: shouldCommit)

        let animGen = UUID()
        self.activeAnimationID = animGen

        let duration: CFTimeInterval = shouldCommit
            ? max(0.09, min(0.16, Double(1.0 - progress) * 0.18))
            : max(0.10, min(0.18, Double(progress) * 0.20))
        let timing = CAMediaTimingFunction(controlPoints: 0.22, 1.0, 0.36, 1.0)
        let parallaxDepth = width * 0.22

        CATransaction.begin()
        CATransaction.setAnimationDuration(duration)
        CATransaction.setAnimationTimingFunction(timing)
        CATransaction.setCompletionBlock { [weak self] in
            guard let self, self.activeAnimationID == animGen else { return }
            self.activeAnimationID = nil
            if shouldCommit {
                self.finalizeCommitImmediately(direction: direction)
            } else {
                self.resetTargetTransform()
                self.removeOverlays()
                self.state = .idle
                self.activeDirection = nil
            }
        }

        if direction == .back {
            let finalTargetX = shouldCommit ? width : 0.0
            let finalUnderX = shouldCommit ? 0.0 : -parallaxDepth
            animateTranslationX(on: target.layer, to: finalTargetX, duration: duration, timing: timing)
            animateTranslationX(on: underlayView?.translationLayer, to: finalUnderX, duration: duration, timing: timing)
            animateTranslationX(on: edgeShadowView?.translationLayer, to: finalTargetX, duration: duration, timing: timing)
            if !shouldCommit {
                animateOpacity(on: edgeShadowView, to: 0.0, duration: duration, timing: timing)
            }
            animateOpacity(on: dimVeilView, to: shouldCommit ? 0.0 : 1.0, duration: duration, timing: timing)
        } else {
            let finalIncomingX = shouldCommit ? 0.0 : width
            let finalCurrentX = shouldCommit ? -parallaxDepth : 0.0
            animateTranslationX(on: forwardSlideView?.translationLayer, to: finalIncomingX, duration: duration, timing: timing)
            animateTranslationX(on: target.layer, to: finalCurrentX, duration: duration, timing: timing)
            animateTranslationX(on: edgeShadowView?.translationLayer, to: finalIncomingX, duration: duration, timing: timing)
            if !shouldCommit {
                animateOpacity(on: edgeShadowView, to: 0.0, duration: duration, timing: timing)
            }
            animateOpacity(on: dimVeilView, to: shouldCommit ? 1.0 : 0.0, duration: duration, timing: timing)
        }

        CATransaction.commit()
    }

    private func animateTranslationX(on layer: CALayer?, to targetX: CGFloat, duration: CFTimeInterval, timing: CAMediaTimingFunction) {
        guard let layer else { return }
        let currentTransform = layer.presentation()?.transform ?? layer.transform
        let targetTransform = CATransform3DMakeTranslation(targetX, 0, 0)
        let anim = CABasicAnimation(keyPath: "transform")
        anim.preferFullRefreshRate()
        anim.fromValue = NSValue(caTransform3D: currentTransform)
        anim.toValue = NSValue(caTransform3D: targetTransform)
        anim.duration = duration
        anim.timingFunction = timing
        layer.transform = targetTransform
        layer.add(anim, forKey: "swipeSettle")
    }

    private func animateOpacity(on view: NSView?, to targetOpacity: Float, duration: CFTimeInterval, timing: CAMediaTimingFunction) {
        guard let view, let layer = view.layer else { return }
        let currentOpacity = layer.presentation()?.opacity ?? layer.opacity
        let anim = CABasicAnimation(keyPath: "opacity")
        anim.preferFullRefreshRate()
        anim.fromValue = currentOpacity
        anim.toValue = targetOpacity
        anim.duration = duration
        anim.timingFunction = timing
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        view.alphaValue = CGFloat(targetOpacity)
        layer.opacity = targetOpacity
        CATransaction.commit()
        layer.add(anim, forKey: "swipeOpacity")
    }

    private func fadeOutAndCleanup(duration: TimeInterval) {
        settleTimer?.invalidate()
        settleTimer = nil
        let toFade: [NSView] = [underlayView, forwardSlideView, dimVeilView, edgeShadowView].compactMap { $0 }
        guard !toFade.isEmpty else { return }
        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = duration
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            for v in toFade { v.animator().alphaValue = 0.0 }
        }, completionHandler: { [weak self] in
            for v in toFade { v.removeFromSuperview() }
            if self?.underlayView != nil && toFade.contains(where: { $0 === self?.underlayView }) {
                self?.underlayView = nil
            }
            if self?.forwardSlideView != nil && toFade.contains(where: { $0 === self?.forwardSlideView }) {
                self?.forwardSlideView = nil
            }
            if self?.dimVeilView != nil && toFade.contains(where: { $0 === self?.dimVeilView }) {
                self?.dimVeilView = nil
            }
            if self?.edgeShadowView != nil && toFade.contains(where: { $0 === self?.edgeShadowView }) {
                self?.edgeShadowView = nil
            }
        })
    }

    private func resetTargetTransform() {
        guard let layer = targetPageView?.layer else { return }
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layer.removeAnimation(forKey: "swipeSettle")
        layer.transform = CATransform3DIdentity
        CATransaction.commit()
    }

    private func removeOverlays() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        underlayView?.layer?.zPosition = 0
        underlayView?.removeFromSuperview()
        underlayView = nil
        forwardSlideView?.layer?.zPosition = 0
        forwardSlideView?.removeFromSuperview()
        forwardSlideView = nil
        dimVeilView?.removeFromSuperview()
        dimVeilView = nil
        edgeShadowView?.removeFromSuperview()
        edgeShadowView = nil
        CATransaction.commit()
    }
}

/// GPU-backed resize-safe snapshot view used underneath/above during trackpad swipe navigation.
/// When the window size matches capture size (within 2pt), fills the viewport cleanly; when resized,
/// anchors the snapshot top-left at its original logical dimensions over the page's background color
/// so text and UI never stretch or distort.
final class SwipeSnapshotLayerView: NSView {
    /// Carries the fill and the snapshot; swipes translate this layer, never the view's own backing layer. AppKit
    /// owns a layer-backed view's layer geometry and resets its `transform` on the first display pass after the
    /// view is added: an incoming page parked offscreen that way covered the whole page until the next scroll event
    /// (the white flash on a short forward swipe).
    let translationLayer = CALayer()
    private let imageLayer = CALayer()
    private let capturedLogicalSize: CGSize
    private let isFullBleedBehindToolbar: Bool
    private let topContentInset: CGFloat

    init(frame: NSRect, payload: NavigationSnapshotPayload?, topContentInset: CGFloat = SafariMetrics.toolbarHeight,
         fallbackColor: NSColor? = nil) {
        self.capturedLogicalSize = payload?.logicalSize ?? .zero
        self.isFullBleedBehindToolbar = payload?.isFullBleedBehindToolbar ?? true
        self.topContentInset = max(0.0, topContentInset)
        super.init(frame: frame)
        wantsLayer = true
        layer?.masksToBounds = false
        let bg = payload?.backgroundColor ?? fallbackColor ?? NSColor(srgbRed: 0.94, green: 0.94, blue: 0.95, alpha: 1.0)
        translationLayer.backgroundColor = bg.cgColor
        translationLayer.masksToBounds = true
        translationLayer.frame = bounds
        layer?.addSublayer(translationLayer)

        imageLayer.contentsGravity = .resize
        imageLayer.masksToBounds = true
        if let img = payload?.image, let cg = img.cgImage(forProposedRect: nil, context: nil, hints: nil) {
            imageLayer.contents = cg
            translationLayer.addSublayer(imageLayer)
            if SwipeDebugLog.isEnabled {
                var px = [UInt8](repeating: 0, count: 4)
                let ctx = CGContext(data: &px, width: 1, height: 1, bitsPerComponent: 8, bytesPerRow: 4,
                                    space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
                ctx?.draw(cg, in: CGRect(x: 0, y: 0, width: 1, height: 1))
                SwipeDebugLog.write("snapshot img=\(cg.width)x\(cg.height) avg=\(px) bg=\(bg)")
            }
        } else {
            SwipeDebugLog.write("snapshot MISSING image payload=\(payload != nil) bg=\(bg)")
        }
        layoutImageLayer()
    }

    required init?(coder: NSCoder) { fatalError() }

    override func layout() {
        super.layout()
        layoutImageLayer()
    }

    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    private func layoutImageLayer() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        let b = bounds
        translationLayer.bounds = CGRect(origin: .zero, size: b.size)
        translationLayer.position = CGPoint(x: b.midX, y: b.midY)
        // Non-flipped AppKit coordinates (`y = 0` at bottom): full-bleed native pages span `0..b.height`,
        // whereas web snapshots captured from `webContentHost` span `0..(b.height - topContentInset)`.
        let targetHeight = isFullBleedBehindToolbar ? b.height : max(1.0, b.height - topContentInset)
        let targetRect = CGRect(x: 0.0, y: 0.0, width: b.width, height: targetHeight)
        if capturedLogicalSize.width >= 32, capturedLogicalSize.height >= 32 {
            let dw = abs(targetRect.width - capturedLogicalSize.width)
            let dh = abs(targetRect.height - capturedLogicalSize.height)
            if dw <= 2.0 && dh <= 2.0 {
                imageLayer.frame = targetRect
            } else {
                // Anchor to top-left of the content viewport (`y = targetRect.maxY - capturedHeight`).
                imageLayer.frame = CGRect(
                    x: 0.0,
                    y: targetRect.maxY - capturedLogicalSize.height,
                    width: capturedLogicalSize.width,
                    height: capturedLogicalSize.height
                )
            }
        } else {
            imageLayer.frame = targetRect
        }
        CATransaction.commit()
    }
}

/// Soft vertical gradient drop shadow hugging the leading edge of a sliding page (exact Safari swipe depth).
private final class SwipeEdgeShadowView: NSView {
    /// Translated by swipes instead of the view's backing layer (see `SwipeSnapshotLayerView.translationLayer`).
    var translationLayer: CALayer { grad }
    private let grad = CAGradientLayer()

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        grad.colors = [
            NSColor.black.withAlphaComponent(0.0).cgColor,
            NSColor.black.withAlphaComponent(0.06).cgColor,
            NSColor.black.withAlphaComponent(0.18).cgColor
        ]
        grad.locations = [0.0, 0.55, 1.0]
        grad.startPoint = CGPoint(x: 0.0, y: 0.5)
        grad.endPoint = CGPoint(x: 1.0, y: 0.5)
        grad.frame = bounds
        layer?.addSublayer(grad)
    }

    required init?(coder: NSCoder) { fatalError() }

    override func layout() {
        super.layout()
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        let b = bounds
        grad.bounds = CGRect(origin: .zero, size: b.size)
        grad.position = CGPoint(x: b.midX, y: b.midY)
        CATransaction.commit()
    }
}
