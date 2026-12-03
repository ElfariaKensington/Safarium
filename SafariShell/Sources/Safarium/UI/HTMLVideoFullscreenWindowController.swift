import AppKit
import QuartzCore

/// Dedicated unconstrained window used for Safari-style separate-Space HTML5 video fullscreen.
/// Uses `.titled` + `.fullSizeContentView` with hidden titlebar buttons (matching WebKit's
/// `WebFullScreenWindow`) so AppKit's `customWindowsToEnterFullScreen` / `startCustomAnimation`
/// runs live at 120 Hz during the Space slide rather than using a static borderless snapshot.
final class HTMLVideoFullscreenWindow: NSWindow {
    var onEscapeKeyPressed: (() -> Void)?
    /// Sees every event first; returning true swallows it (pinch zoom / pan of the fullscreen video).
    var eventInterceptor: ((NSEvent) -> Bool)?

    override func sendEvent(_ event: NSEvent) {
        if let eventInterceptor, eventInterceptor(event) { return }
        super.sendEvent(event)
    }

    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { true }

    override func constrainFrameRect(_ frameRect: NSRect, to screen: NSScreen?) -> NSRect {
        frameRect
    }

    override func cancelOperation(_ sender: Any?) {
        onEscapeKeyPressed?()
    }
}

/// Manages a dedicated macOS Full Screen Space window for HTML5 `<video>` / element fullscreen,
/// matching native macOS Safari's GPU zoom / Space-slide enter and exit transitions.
///
/// Animates `contentHostView.layer.transform` directly (single live Chromium `CALayerHost` with
/// zero duplicate `CALayerHost` mirrors, zero off-screen parking, and zero post-animation layer
/// swaps) to avoid `CAContext` ownership flicker and white-frame flashes.
/// Host view that preserves an explicit GPU `layer.transform` across AppKit's internal
/// `_enterFullScreen` layout pass so `toggleFullScreen` never flashes 1 frame at identity.
private final class FullscreenContentHostView: NSView {
    var pinnedTransform: CATransform3D = CATransform3DIdentity {
        didSet { layer?.transform = pinnedTransform }
    }
    override func layout() {
        super.layout()
        if let l = layer, l.animation(forKey: "sxVideoFSTransform") == nil {
            l.transform = pinnedTransform
        }
    }
}

final class HTMLVideoFullscreenWindowController: NSWindowController, NSWindowDelegate {

    private static let transformAnimKey = "sxVideoFSTransform"
    private static let backdropAnimKey = "sxVideoFSBackdrop"

    private let rootView = NSView()
    private let backdropView = NSView()
    private let contentHostView = FullscreenContentHostView()

    private weak var hostedTab: BrowserTabEngine?
    private let videoZoom = FullscreenVideoZoom()
    private var sourceScreenRectProvider: (() -> NSRect)?
    private var fullScreenTargetFrame: NSRect = .zero
    private static var observedFullScreenFrames: [String: NSRect] = [:]

    private var prepareTimer: Timer?
    private var transitionToken: UInt64 = 0
    private var isTransitionInFlight: Bool = false
    private var isCustomAnimationActive: Bool = false
    private var didStartCustomEnterAnimation: Bool = false
    private var didStartCustomExitAnimation: Bool = false
    private var enterAnimationFinished: Bool = false
    private var didEnterFullScreenReceived: Bool = false
    private var didFinalizeEnter: Bool = false
    private var exitAnimationFinished: Bool = false
    private var didExitFullScreenReceived: Bool = false
    private var isExiting: Bool = false
    private var pendingExitAfterEnter: Bool = false
    private var hasReturnedTab: Bool = false

    // Exit "pre-shrink": macOS sometimes switches Spaces with an instant cut as soon as the exit starts (seen on
    // SDR YouTube videos; HDR ones slid), so a shrink run during AppKit's exit plays on a window that is no longer
    // on screen. And Blink leaves fullscreen first, so the live content at that point is YouTube's windowed page
    // laid out at screen size, not the video. So the exit shrink runs BEFORE toggleFullScreen, inside the
    // fullscreen Space, on a still of the video (kept fresh by the page's still stream, ~20-30/s).
    private let exitStillLayer = CALayer()
    private var latestStill: (image: CGImage, at: CFTimeInterval)?
    private var stillWaiter: ((CGImage?) -> Void)?
    private var didPreShrinkExit = false

    private static let debugEnabled = ProcessInfo.processInfo.environment["SAFARIUM_FS_DEBUG"] == "1"
    private func dbg(_ msg: String) {
        guard Self.debugEnabled else { return }
        fputs(String(format: "[vfs %.3f] %@\n", CACurrentMediaTime(), msg), stderr)
    }

    /// The source rect is the video's displayed picture (not a container): scale the fullscreen content so its
    /// centered, aspect-fitted video lands exactly on that rect (letterbox bars overhang it) instead of fitting
    /// the whole screen inside it, which left the video smaller than the in-page one at hand-over.
    var fillsSourceRect = false

    /// Latest still of the page's video (from the page's still stream).
    func receiveVideoStill(_ image: CGImage) {
        latestStill = (image, CACurrentMediaTime())
        if !exitStillLayer.isHidden {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            exitStillLayer.contents = image
            CATransaction.commit()
        }
        if let waiter = stillWaiter {
            stillWaiter = nil
            waiter(image)
        }
    }

    /// The returned tab has painted in the browser window: stop covering it while AppKit finishes the exit.
    func hideExitOverlay() {
        guard didPreShrinkExit, let win = window, win.isVisible else { return }
        dbg("exit overlay hidden (browser page painted)")
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        win.alphaValue = 0.0
        CATransaction.commit()
        // Take it off screen now, not at windowDidExitFullScreen: a (transparent) window over the page's HDR video
        // kept it out of the display overlay, and its removal later re-promoted it with 2 black frames.
        win.orderOut(nil)
    }

    /// Called once the enter has settled (fullscreen, live, focused).
    var onDidFinishEnter: (() -> Void)?

    /// Called right before the enter zoom makes this window visible.
    var onWillStartEnterZoom: (() -> Void)?

    /// Called when the user exits macOS Full Screen directly (e.g., Mission Control, ^⌘F, or Esc).
    var onUserInitiatedExit: (() -> Void)?
    /// Called to return the hosted tab back to its owning browser window's `webContentHost`.
    var onReturnTabToBrowser: ((BrowserTabEngine) -> Void)?
    /// Called once the exit transition has completely finished and this window has closed.
    var onDidFinishExit: (() -> Void)?

    var isCurrentlyFullScreenOrTransitioning: Bool {
        guard let win = window else { return false }
        return isTransitionInFlight || win.styleMask.contains(.fullScreen) || prepareTimer != nil
    }

    init(screen: NSScreen) {
        let initialFrame = Self.fullScreenFrame(for: screen)
        let win = HTMLVideoFullscreenWindow(
            contentRect: initialFrame,
            styleMask: [.titled, .resizable, .fullSizeContentView],
            backing: .buffered,
            defer: false,
            screen: screen
        )
        win.title = "Safarium Fullscreen"
        win.titleVisibility = .hidden
        win.titlebarAppearsTransparent = true
        win.titlebarSeparatorStyle = .none
        win.standardWindowButton(.closeButton)?.isHidden = true
        win.standardWindowButton(.miniaturizeButton)?.isHidden = true
        win.standardWindowButton(.zoomButton)?.isHidden = true
        win.standardWindowButton(.closeButton)?.superview?.isHidden = true
        win.collectionBehavior = [.fullScreenPrimary]
        win.backgroundColor = .clear
        win.isOpaque = false
        win.hasShadow = false
        win.isRestorable = false
        win.isReleasedWhenClosed = false
        win.acceptsMouseMovedEvents = true
        win.level = .normal

        super.init(window: win)
        win.delegate = self
        win.eventInterceptor = { [weak self, weak win] event in
            guard let self, let win, [.magnify, .smartMagnify, .scrollWheel].contains(event.type) else { return false }
            if event.type != .scrollWheel {
                self.dbg("zoom event type=\(event.type.rawValue) video=\(self.fillsSourceRect) entered=\(self.didFinalizeEnter) exiting=\(self.isExiting) transition=\(self.isTransitionInFlight) fs=\(win.styleMask.contains(.fullScreen))")
            }
            guard self.fillsSourceRect, self.didFinalizeEnter, !self.isExiting, !self.isTransitionInFlight,
                  win.styleMask.contains(.fullScreen) else { return false }
            return self.videoZoom.handle(event, in: win)
        }
        win.onEscapeKeyPressed = { [weak self] in
            guard let self else { return }
            self.onUserInitiatedExit?()
            self.beginExit()
        }

        rootView.wantsLayer = true
        rootView.layer?.masksToBounds = false
        rootView.layer?.backgroundColor = NSColor.clear.cgColor
        rootView.frame = NSRect(origin: .zero, size: initialFrame.size)
        win.contentView = rootView

        backdropView.wantsLayer = true
        backdropView.frame = rootView.bounds
        backdropView.autoresizingMask = [.width, .height]
        backdropView.layer?.backgroundColor = NSColor.black.cgColor
        backdropView.layer?.opacity = 0.0
        backdropView.layer?.actions = ["opacity": NSNull(), "bounds": NSNull(), "position": NSNull()]
        rootView.addSubview(backdropView)

        // Keep `contentHostView` at `rootView.bounds`, non-hidden, `alphaValue = 1.0`, and unclipped
        // (`masksToBounds = false`) so macOS WindowServer can promote Chromium's HDR/EDR video
        // `CALayerHost` directly to a hardware display overlay without brightness oscillation.
        contentHostView.wantsLayer = true
        contentHostView.frame = rootView.bounds
        contentHostView.autoresizingMask = [.width, .height]
        contentHostView.isHidden = false
        contentHostView.alphaValue = 1.0
        contentHostView.layer?.masksToBounds = false
        contentHostView.layer?.actions = ["transform": NSNull(), "bounds": NSNull(), "position": NSNull()]
        rootView.addSubview(contentHostView)

        exitStillLayer.isHidden = true
        exitStillLayer.contentsGravity = .resizeAspectFill
        exitStillLayer.masksToBounds = true
        exitStillLayer.backgroundColor = NSColor.black.cgColor
        exitStillLayer.zPosition = 100
        exitStillLayer.actions = ["position": NSNull(), "bounds": NSNull(), "contents": NSNull(),
                                  "hidden": NSNull(), "opacity": NSNull()]
        rootView.layer?.addSublayer(exitStillLayer)

        self.fullScreenTargetFrame = initialFrame
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    deinit {
        prepareTimer?.invalidate()
        prepareTimer = nil
    }

    // MARK: - Public Lifecycle

    /// Reparents `tab` into this dedicated fullscreen window (ordered invisibly behind `browserWindowNumber`
    /// with `contentHostView.isHidden == false` so Chromium actively composites its fullscreen video frame),
    /// waits briefly for the first fullscreen-sized frame, then launches the macOS Space-slide + GPU zoom.
    func beginEnter(
        tab: BrowserTabEngine,
        screen: NSScreen,
        browserWindowNumber: Int,
        sourceScreenRectProvider: @escaping () -> NSRect
    ) {
        guard let win = window else { return }
        self.hostedTab = tab
        videoZoom.attach(to: tab)
        videoZoom.reset()
        self.sourceScreenRectProvider = sourceScreenRectProvider
        self.isExiting = false
        self.pendingExitAfterEnter = false
        self.hasReturnedTab = false
        self.didStartCustomEnterAnimation = false
        self.didStartCustomExitAnimation = false
        self.enterAnimationFinished = false
        self.didEnterFullScreenReceived = false
        self.didFinalizeEnter = false
        self.exitAnimationFinished = false
        self.didExitFullScreenReceived = false
        self.fullScreenTargetFrame = Self.fullScreenFrame(for: screen)

        transitionToken &+= 1
        let token = transitionToken

        win.isOpaque = false
        win.backgroundColor = .clear
        win.hasShadow = false
        if win.frame != fullScreenTargetFrame {
            win.setFrame(fullScreenTargetFrame, display: false)
        }
        let initialSourceRect = resolvedSourceScreenRect(for: win)
        let initialTransform = transformForFittingContent(in: initialSourceRect, window: win)

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        backdropView.isHidden = false
        backdropView.layer?.removeAllAnimations()
        backdropView.layer?.opacity = 0.0
        contentHostView.layer?.removeAllAnimations()
        contentHostView.frame = rootView.bounds
        contentHostView.pinnedTransform = initialTransform
        contentHostView.isHidden = false
        contentHostView.alphaValue = 1.0
        // Order `win` above `browserWindow` with `alphaValue = 0.01` during prep:
        // macOS treats it as un-occluded so Chromium composites live fullscreen video frames
        // (preventing a solid-black zoom), while keeping the intermediate resize invisible
        // until `#movie_player` has actually laid out at fullscreen dimensions.
        win.alphaValue = 0.01
        CATransaction.commit()

        // Reparent directly without `detachFromParentView()` (which calls `SetFocus(false)` and causes
        // Chromium to drop `document.fullscreenElement`!).
        tab.attach(to: contentHostView)
        tab.contentView.frame = contentHostView.bounds
        tab.contentView.isHidden = false
        tab.contentView.alphaValue = 1.0
        tab.contentView.layer?.isHidden = false
        tab.setTabActive(true)

        if browserWindowNumber > 0 {
            win.order(.above, relativeTo: browserWindowNumber)
        } else {
            win.orderFrontRegardless()
        }

        let targetSize = fullScreenTargetFrame.size
        let baselineViewport = tab.viewportHeight
        let started = CACurrentMediaTime()
        var matchedAt: CFTimeInterval?
        var relaidOutAt: CFTimeInterval?

        prepareTimer?.invalidate()
        let timer = Timer(timeInterval: 1.0 / 60.0, repeats: true) { [weak self, weak win] t in
            guard let self, let win, self.transitionToken == token, let tab = self.hostedTab else {
                t.invalidate()
                return
            }
            let now = CACurrentMediaTime()
            let shown = tab.displayedContentFrameSize
            if matchedAt == nil,
               abs(shown.width - targetSize.width) < 2.0,
               abs(shown.height - targetSize.height) < 2.0 {
                matchedAt = now
            }
            if relaidOutAt == nil, abs(tab.viewportHeight - baselineViewport) > 2.0 {
                relaidOutAt = now
            }
            let ready = (matchedAt.map { now - $0 > 0.050 } ?? false)
                && ((relaidOutAt.map { now - $0 > 0.050 } ?? false) || (matchedAt.map { now - $0 > 0.20 } ?? false))
            guard ready || (now - started) > 0.40 else { return }
            t.invalidate()
            self.prepareTimer = nil
            self.dbg("enter prepared in \(Int((now - started)*1000))ms shown=\(shown) target=\(targetSize) matched=\(matchedAt != nil) relaid=\(relaidOutAt != nil)")
            self.launchFullScreenEnter(window: win, token: token)
        }
        RunLoop.main.add(timer, forMode: .common)
        prepareTimer = timer
    }

    /// Exits fullscreen with a smooth GPU shrink back into `sourceScreenRectProvider()` while
    /// macOS slides Desktop 1 (with the untouched browser window) back in from the left.
    /// Keeps `tab` at fullscreen size until the shrink finishes so the live view never crops
    /// or shows the windowed watch page during the exit animation.
    func beginExit() {
        guard let win = window, !isExiting else { return }
        if prepareTimer != nil {
            cancelImmediately()
            return
        }
        if isTransitionInFlight && !win.styleMask.contains(.fullScreen) {
            pendingExitAfterEnter = true
            return
        }
        isExiting = true
        // The exit shrinks a still of the whole frame: drop the zoom first so the picture doesn't jump.
        videoZoom.reset()
        didStartCustomExitAnimation = false
        exitAnimationFinished = false
        didExitFullScreenReceived = false
        transitionToken &+= 1

        guard win.styleMask.contains(.fullScreen) else {
            prepareExitTransitionState()
            finishExitAndClose()
            return
        }
        let token = transitionToken
        let requestedAt = CACurrentMediaTime()
        // The shell asked the page for a still just before calling us; wait for it (<=200 ms).
        var fired = false
        let proceed: (CGImage?) -> Void = { [weak self, weak win] image in
            guard !fired else { return }
            fired = true
            guard let self, let win, self.transitionToken == token, self.isExiting else { return }
            self.dbg("exit still \(image != nil ? "ready" : "missing") after \(Int((CACurrentMediaTime() - requestedAt) * 1000))ms")
            if let image {
                self.preShrinkExit(window: win, still: image, token: token)
            } else {
                self.prepareExitTransitionState()
                self.isCustomAnimationActive = true
                win.toggleFullScreen(nil)
            }
        }
        // A still from the in-fullscreen periodic grab (<=0.4 s old) covers at once: waiting let YouTube's windowed
        // relayout of the live view show for a few frames.
        if let s = latestStill, requestedAt - s.at < 0.4 {
            proceed(s.image)
        } else {
            stillWaiter = proceed
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.2) { [weak self] in
                guard let self else { return }
                self.stillWaiter = nil
                // No fresh still: an older one (<2 s) still beats the stale placeholder; none -> old path.
                proceed(self.latestStill.flatMap { requestedAt - $0.at < 2.0 ? $0.image : nil })
            }
        }
    }

    private func preShrinkExit(window win: NSWindow, still: CGImage, token: UInt64) {
        let bounds = rootView.bounds
        let iw = CGFloat(still.width), ih = CGFloat(still.height)
        let fit = min(bounds.width / max(1, iw), bounds.height / max(1, ih))
        let from = NSRect(x: bounds.midX - iw * fit / 2, y: bounds.midY - ih * fit / 2, width: iw * fit, height: ih * fit)
        let to = rootView.convert(win.convertFromScreen(resolvedSourceScreenRect(for: win)), from: nil)
        dbg("pre-shrink exit from=\(NSStringFromRect(from)) to=\(NSStringFromRect(to))")
        didPreShrinkExit = true
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        backdropView.isHidden = false
        backdropView.layer?.removeAllAnimations()
        backdropView.layer?.opacity = 1.0
        // Hide (not detach) the live view: Chromium keeps compositing, so the still stream keeps flowing.
        contentHostView.layer?.opacity = 0.0
        exitStillLayer.contents = still
        exitStillLayer.frame = from
        exitStillLayer.isHidden = false
        CATransaction.commit()
        CATransaction.flush()

        let duration = 0.32
        let timing = CAMediaTimingFunction(controlPoints: 0.25, 0.1, 0.25, 1.0)
        CATransaction.begin()
        CATransaction.setAnimationDuration(duration)
        CATransaction.setAnimationTimingFunction(timing)
        CATransaction.setCompletionBlock { [weak self, weak win] in
            guard let self, let win, self.transitionToken == token, self.isExiting else { return }
            // The tab stays here (hidden, still compositing, so stills keep flowing) until windowDidExitFullScreen:
            // handing it back earlier (2026-11-30) didn't let it paint sooner (the browser window's Space isn't
            // visible yet) and froze the stills for the whole AppKit hold.
            self.isCustomAnimationActive = true
            win.toggleFullScreen(nil)
        }
        let pos = CABasicAnimation(keyPath: "position")
        pos.preferFullRefreshRate()
        pos.fromValue = NSValue(point: NSPoint(x: from.midX, y: from.midY))
        pos.toValue = NSValue(point: NSPoint(x: to.midX, y: to.midY))
        let size = CABasicAnimation(keyPath: "bounds.size")
        size.preferFullRefreshRate()
        size.fromValue = NSValue(size: from.size)
        size.toValue = NSValue(size: to.size)
        exitStillLayer.position = NSPoint(x: to.midX, y: to.midY)
        exitStillLayer.bounds = NSRect(origin: .zero, size: to.size)
        exitStillLayer.add(pos, forKey: "sxExitPos")
        exitStillLayer.add(size, forKey: "sxExitSize")
        CATransaction.commit()
    }

    /// Aborts any in-flight preparation/transition immediately and returns the tab to the browser window.
    func cancelImmediately() {
        transitionToken &+= 1
        prepareTimer?.invalidate()
        prepareTimer = nil
        isExiting = true
        pendingExitAfterEnter = false
        isCustomAnimationActive = false
        isTransitionInFlight = false
        if let win = window {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            win.alphaValue = 0.0
            win.orderOut(nil)
            CATransaction.commit()
            CATransaction.flush()
        }
        returnTabToBrowserIfNeeded()
        resetLayerAnimations()
        if let win = window {
            if win.styleMask.contains(.fullScreen) {
                win.toggleFullScreen(nil)
            }
            win.close()
        }
        onDidFinishExit?()
    }

    // MARK: - Enter / Exit Animation Plumbing

    private func transformForFittingContent(in screenRect: NSRect, window: NSWindow) -> CATransform3D {
        let localRect = rootView.convert(window.convertFromScreen(screenRect), from: nil)
        let w = max(1.0, contentHostView.bounds.width)
        let h = max(1.0, contentHostView.bounds.height)
        let scale = fillsSourceRect ? max(localRect.width / w, localRect.height / h) : min(localRect.width / w, localRect.height / h)
        let scaledW = w * scale
        let scaledH = h * scale
        let dx = localRect.midX - scaledW * 0.5
        let dy = localRect.midY - scaledH * 0.5
        var t = CATransform3DIdentity
        t = CATransform3DTranslate(t, dx, dy, 0.0)
        t = CATransform3DScale(t, scale, scale, 1.0)
        return t
    }

    private func launchFullScreenEnter(window: NSWindow, token: UInt64) {
        guard transitionToken == token, !isExiting else { return }
        onWillStartEnterZoom?()
        let sourceRect = resolvedSourceScreenRect(for: window)
        let startTransform = transformForFittingContent(in: sourceRect, window: window)

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        backdropView.isHidden = false
        backdropView.layer?.removeAllAnimations()
        backdropView.layer?.opacity = 0.0
        contentHostView.layer?.removeAllAnimations()
        contentHostView.pinnedTransform = startTransform
        contentHostView.isHidden = false
        contentHostView.alphaValue = 1.0
        window.isOpaque = false
        window.backgroundColor = .clear
        window.hasShadow = false
        window.alphaValue = 1.0
        CATransaction.commit()
        CATransaction.flush()

        dbg("launchFullScreenEnter sourceRect=\(NSStringFromRect(sourceRect)) winFrame=\(NSStringFromRect(window.frame))")
        window.orderFrontRegardless()
        isCustomAnimationActive = true
        window.toggleFullScreen(nil)
    }

    private func prepareExitTransitionState() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        backdropView.isHidden = false
        backdropView.layer?.removeAllAnimations()
        backdropView.layer?.opacity = 1.0
        contentHostView.layer?.removeAllAnimations()
        contentHostView.pinnedTransform = CATransform3DIdentity
        CATransaction.commit()
    }

    private func animateContentTransform(
        to targetTransform: CATransform3D,
        backdropTo: Float,
        duration: TimeInterval,
        token: UInt64,
        completion: @escaping () -> Void
    ) {
        let animDuration = max(0.24, duration - 0.03)
        let timing = CAMediaTimingFunction(controlPoints: 0.25, 0.1, 0.25, 1.0)

        CATransaction.begin()
        CATransaction.setAnimationDuration(animDuration)
        CATransaction.setAnimationTimingFunction(timing)
        CATransaction.setCompletionBlock { [weak self] in
            guard let self, self.transitionToken == token else { return }
            completion()
        }
        if let contentLayer = contentHostView.layer {
            let fromTransform = contentLayer.presentation()?.transform ?? contentLayer.transform
            let anim = CABasicAnimation(keyPath: "transform")
            anim.preferFullRefreshRate()
            anim.fromValue = NSValue(caTransform3D: fromTransform)
            anim.toValue = NSValue(caTransform3D: targetTransform)
            anim.duration = animDuration
            anim.timingFunction = timing
            anim.fillMode = .forwards
            anim.isRemovedOnCompletion = false
            contentHostView.pinnedTransform = targetTransform
            contentLayer.add(anim, forKey: Self.transformAnimKey)
        }
        if let backdropLayer = backdropView.layer {
            let fromOpacity = backdropLayer.presentation()?.opacity ?? backdropLayer.opacity
            if abs(fromOpacity - backdropTo) > 0.001 {
                let fade = CABasicAnimation(keyPath: "opacity")
                fade.preferFullRefreshRate()
                fade.fromValue = fromOpacity
                fade.toValue = backdropTo
                fade.duration = backdropTo > 0.5 ? animDuration * 0.72 : animDuration * 0.85
                fade.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                fade.fillMode = .forwards
                fade.isRemovedOnCompletion = false
                backdropLayer.opacity = backdropTo
                backdropLayer.add(fade, forKey: Self.backdropAnimKey)
            }
        }
        CATransaction.commit()
    }

    private func resetLayerAnimations() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        contentHostView.layer?.removeAnimation(forKey: Self.transformAnimKey)
        contentHostView.pinnedTransform = CATransform3DIdentity
        backdropView.layer?.removeAnimation(forKey: Self.backdropAnimKey)
        exitStillLayer.removeAllAnimations()
        exitStillLayer.isHidden = true
        exitStillLayer.contents = nil
        contentHostView.layer?.opacity = 1.0
        CATransaction.commit()
    }

    private func finalizeEnterIfReady() {
        guard !didFinalizeEnter, enterAnimationFinished && didEnterFullScreenReceived, !isExiting else { return }
        didFinalizeEnter = true
        dbg("finalizeEnterIfReady frame=\(NSStringFromRect(window?.frame ?? .zero))")
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        contentHostView.layer?.removeAnimation(forKey: Self.transformAnimKey)
        contentHostView.pinnedTransform = CATransform3DIdentity
        backdropView.layer?.removeAnimation(forKey: Self.backdropAnimKey)
        backdropView.layer?.opacity = 1.0
        backdropView.isHidden = true
        if let win = window {
            win.isOpaque = true
            win.backgroundColor = .black
        }
        CATransaction.commit()
        window?.makeKeyAndOrderFront(nil)
        hostedTab?.focusWebContent()
        onDidFinishEnter?()

        if pendingExitAfterEnter {
            pendingExitAfterEnter = false
            beginExit()
        }
    }

    private func finalizeExitIfReady() {
        guard exitAnimationFinished && didExitFullScreenReceived else { return }
        dbg("finalizeExitIfReady")
        finishExitAndClose()
    }

    private func returnTabToBrowserIfNeeded() {
        guard !hasReturnedTab, let tab = hostedTab else { return }
        hasReturnedTab = true
        onReturnTabToBrowser?(tab)
    }

    private func finishExitAndClose() {
        isTransitionInFlight = false
        isCustomAnimationActive = false
        // Hide and order out the fullscreen window FIRST while `contentHostView.layer.transform`
        // is still pinned at `endTransform`, so resetting animations never pops the video back to
        // fullscreen for a frame right before the window disappears.
        // (Returning the tab before ordering out was tried 2026-11-30: Chromium showed white MORE often.)
        if let win = window {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            win.alphaValue = 0.0
            win.orderOut(nil)
            CATransaction.commit()
            CATransaction.flush()
        }
        returnTabToBrowserIfNeeded()
        resetLayerAnimations()
        window?.close()
        onDidFinishExit?()
    }

    private func resolvedSourceScreenRect(for window: NSWindow) -> NSRect {
        if let rect = sourceScreenRectProvider?(), rect.width > 40, rect.height > 40 {
            return rect
        }
        let f = window.screen?.visibleFrame ?? fullScreenTargetFrame
        return f.insetBy(dx: f.width * 0.12, dy: f.height * 0.12)
    }

    private static func screenKey(_ screen: NSScreen) -> String {
        let id = (screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.intValue ?? 0
        return "\(id):\(Int(screen.frame.width))x\(Int(screen.frame.height))"
    }

    private static func fullScreenFrame(for screen: NSScreen) -> NSRect {
        if let observed = observedFullScreenFrames[screenKey(screen)] {
            return observed
        }
        if screen.safeAreaInsets.top > 0 {
            // AppKit places notched-display Full Screen windows 1 pt below the safe area top edge
            // (e.g. 1329 - 38 - 1 = 1290), avoiding a 1 pt resize flash at `windowDidEnterFullScreen`.
            let targetH = max(200.0, Foundation.floor(screen.frame.height - screen.safeAreaInsets.top - 1.0))
            return NSRect(x: screen.frame.minX, y: screen.frame.minY, width: screen.frame.width, height: targetH)
        }
        return screen.frame
    }

    // MARK: - NSWindowDelegate (Custom Space Fullscreen Animations)

    func window(_ window: NSWindow, willUseFullScreenPresentationOptions proposedOptions: NSApplication.PresentationOptions) -> NSApplication.PresentationOptions {
        [.fullScreen, .autoHideMenuBar, .autoHideDock]
    }

    func customWindowsToEnterFullScreen(for window: NSWindow, on screen: NSScreen) -> [NSWindow]? {
        dbg("customWindowsToEnterFullScreen active=\(isCustomAnimationActive)")
        guard isCustomAnimationActive else { return nil }
        return [window]
    }

    func customWindowsToExitFullScreen(for window: NSWindow) -> [NSWindow]? {
        dbg("customWindowsToExitFullScreen active=\(isCustomAnimationActive) preShrunk=\(didPreShrinkExit)")
        // (Returning nil after a pre-shrink to get AppKit's default exit was tried 2026-11-30: ~1 s frozen hold.)
        guard isCustomAnimationActive else { return nil }
        return [window]
    }

    func window(_ window: NSWindow, startCustomAnimationToEnterFullScreenOn screen: NSScreen, withDuration duration: TimeInterval) {
        dbg("startCustomEnter duration=\(duration) winFrame=\(NSStringFromRect(window.frame)) screen=\(NSStringFromRect(screen.frame))")
        didStartCustomEnterAnimation = true
        enterAnimationFinished = false
        let targetFrame = Self.fullScreenFrame(for: screen)
        fullScreenTargetFrame = targetFrame

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        window.isOpaque = false
        window.hasShadow = false
        window.backgroundColor = .clear
        if window.frame != targetFrame {
            window.setFrame(targetFrame, display: false)
            contentHostView.frame = rootView.bounds
            hostedTab?.contentView.frame = contentHostView.bounds
            contentHostView.layer?.transform = transformForFittingContent(
                in: resolvedSourceScreenRect(for: window),
                window: window
            )
        }
        CATransaction.commit()

        transitionToken &+= 1
        let token = transitionToken
        animateContentTransform(
            to: CATransform3DIdentity,
            backdropTo: 1.0,
            duration: duration,
            token: token
        ) { [weak self] in
            guard let self else { return }
            self.enterAnimationFinished = true
            self.finalizeEnterIfReady()
        }
    }

    func window(_ window: NSWindow, startCustomAnimationToExitFullScreenWithDuration duration: TimeInterval) {
        dbg("startCustomExit duration=\(duration) winFrame=\(NSStringFromRect(window.frame))")
        if Self.debugEnabled {
            // SAFARIUM_FS_DEBUG: sample what the exit actually shows (window + presented content scale).
            let t0 = CACurrentMediaTime()
            Timer.scheduledTimer(withTimeInterval: 0.04, repeats: true) { [weak self, weak window] t in
                guard let self, let window, CACurrentMediaTime() - t0 < 1.2 else { t.invalidate(); return }
                let p = self.contentHostView.layer?.presentation()?.transform ?? CATransform3DIdentity
                self.dbg(String(format: "exit probe t=%.0f scale=%.3f tx=%.0f ty=%.0f vis=%d active=%d alpha=%.2f occl=%d key=%d frame=%@",
                                (CACurrentMediaTime() - t0) * 1000, p.m11, p.m41, p.m42, window.isVisible ? 1 : 0,
                                window.isOnActiveSpace ? 1 : 0, window.alphaValue,
                                window.occlusionState.contains(.visible) ? 1 : 0, window.isKeyWindow ? 1 : 0,
                                NSStringFromRect(window.frame)))
            }
        }
        didStartCustomExitAnimation = true
        exitAnimationFinished = false
        if didPreShrinkExit {
            // Already shrunk: just let the black fade so a sliding desktop shows; the still stays on the rect.
            window.isOpaque = false
            window.backgroundColor = .clear
            transitionToken &+= 1
            let token = transitionToken
            CATransaction.begin()
            CATransaction.setAnimationDuration(max(0.24, duration - 0.03))
            CATransaction.setCompletionBlock { [weak self] in
                guard let self, self.transitionToken == token else { return }
                self.exitAnimationFinished = true
                self.finalizeExitIfReady()
            }
            let fade = CABasicAnimation(keyPath: "opacity")
            fade.preferFullRefreshRate()
            fade.fromValue = 1.0
            fade.toValue = 0.0
            backdropView.layer?.opacity = 0.0
            backdropView.layer?.add(fade, forKey: Self.backdropAnimKey)
            CATransaction.commit()
            return
        }
        let targetRect = resolvedSourceScreenRect(for: window)
        let endTransform = transformForFittingContent(in: targetRect, window: window)

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        window.isOpaque = false
        window.hasShadow = false
        window.backgroundColor = .clear
        backdropView.layer?.opacity = 1.0
        contentHostView.layer?.transform = CATransform3DIdentity
        CATransaction.commit()

        transitionToken &+= 1
        let token = transitionToken
        animateContentTransform(
            to: endTransform,
            backdropTo: 0.0,
            duration: duration,
            token: token
        ) { [weak self] in
            guard let self else { return }
            self.exitAnimationFinished = true
            // (Handing the tab back here, ~0.3 s before windowDidExitFullScreen, was tried 2026-11-30: white
            // frames and longer video freezes. The browser window isn't settled until AppKit finishes.)
            self.finalizeExitIfReady()
        }
    }

    func windowWillEnterFullScreen(_ notification: Notification) {
        isTransitionInFlight = true
    }

    func windowDidEnterFullScreen(_ notification: Notification) {
        dbg("windowDidEnterFullScreen frame=\(NSStringFromRect(window?.frame ?? .zero)) animDone=\(enterAnimationFinished)")
        isTransitionInFlight = false
        isCustomAnimationActive = false
        didEnterFullScreenReceived = true
        if let win = window {
            if let scr = win.screen {
                Self.observedFullScreenFrames[Self.screenKey(scr)] = win.frame
            }
            fullScreenTargetFrame = win.frame
        }
        // Finalize immediately when AppKit finishes the Space transition so WindowServer never
        // holds a lingering fillMode=.forwards animation on the live video layer (which caused black frames).
        enterAnimationFinished = true
        finalizeEnterIfReady()
    }

    func windowDidFailToEnterFullScreen(_ window: NSWindow) {
        isTransitionInFlight = false
        isCustomAnimationActive = false
        finishExitAndClose()
    }

    func windowWillExitFullScreen(_ notification: Notification) {
        isTransitionInFlight = true
        if !isExiting {
            isExiting = true
            didStartCustomExitAnimation = false
            exitAnimationFinished = false
            didExitFullScreenReceived = false
            isCustomAnimationActive = true
            prepareExitTransitionState()
            onUserInitiatedExit?()
        }
    }

    func windowDidExitFullScreen(_ notification: Notification) {
        dbg("windowDidExitFullScreen animDone=\(exitAnimationFinished)")
        isTransitionInFlight = false
        isCustomAnimationActive = false
        didExitFullScreenReceived = true
        if !didStartCustomExitAnimation {
            exitAnimationFinished = true
        }
        finalizeExitIfReady()
    }

    func windowDidFailToExitFullScreen(_ window: NSWindow) {
        finishExitAndClose()
    }
}
