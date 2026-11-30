import AppKit
import QuartzCore

/// Dedicated unconstrained window used for Safari-style separate-Space HTML5 video fullscreen.
/// Uses `.titled` + `.fullSizeContentView` with hidden titlebar buttons (matching WebKit's
/// `WebFullScreenWindow`) so AppKit's `customWindowsToEnterFullScreen` / `startCustomAnimation`
/// runs live at 120 Hz during the Space slide rather than using a static borderless snapshot.
final class HTMLVideoFullscreenWindow: NSWindow {
    var onEscapeKeyPressed: (() -> Void)?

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
final class HTMLVideoFullscreenWindowController: NSWindowController, NSWindowDelegate {

    private let rootView = NSView()
    private let contentHostView = NSView()
    private var backdropLayer: CALayer?
    private var animationLayer: CALayer?

    private weak var hostedTab: BrowserTabEngine?
    private var sourceScreenRectProvider: (() -> NSRect)?
    private var fullScreenTargetFrame: NSRect = .zero
    private static var observedFullScreenFrames: [String: NSRect] = [:]

    private var prepareTimer: Timer?
    private var transitionToken: UInt64 = 0
    private var isTransitionInFlight: Bool = false
    private var isCustomAnimationActive: Bool = false
    private var isExiting: Bool = false
    private var pendingExitAfterEnter: Bool = false
    private var hasReturnedTab: Bool = false

    private static let debugEnabled = ProcessInfo.processInfo.environment["SAFARIUM_FS_DEBUG"] == "1"
    private func dbg(_ msg: String) {
        guard Self.debugEnabled else { return }
        fputs(String(format: "[vfs %.3f] %@\n", CACurrentMediaTime(), msg), stderr)
    }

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
        win.onEscapeKeyPressed = { [weak self] in
            guard let self else { return }
            self.onUserInitiatedExit?()
            self.beginExit()
        }

        rootView.wantsLayer = true
        rootView.layer?.masksToBounds = true
        rootView.frame = NSRect(origin: .zero, size: initialFrame.size)
        win.contentView = rootView

        // Keep `contentHostView` non-hidden and `alphaValue = 1.0` at all times so Chromium's
        // RenderWidgetHostViewCocoa never drops its IOSurface or flashes white on reveal.
        // During zoom animations, we park it off-origin (clipped by `rootView.layer.masksToBounds`).
        contentHostView.wantsLayer = true
        contentHostView.frame = rootView.bounds
        contentHostView.isHidden = false
        contentHostView.alphaValue = 1.0
        rootView.addSubview(contentHostView)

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
        self.sourceScreenRectProvider = sourceScreenRectProvider
        self.isExiting = false
        self.pendingExitAfterEnter = false
        self.hasReturnedTab = false
        self.fullScreenTargetFrame = Self.fullScreenFrame(for: screen)

        transitionToken &+= 1
        let token = transitionToken

        win.alphaValue = 0.001
        win.isOpaque = false
        win.backgroundColor = .clear
        win.hasShadow = false
        win.setFrame(fullScreenTargetFrame, display: true)
        contentHostView.frame = rootView.bounds
        contentHostView.isHidden = false
        contentHostView.alphaValue = 1.0

        // Reparent directly without `detachFromParentView()` (which calls `SetFocus(false)` and causes
        // Chromium to drop `document.fullscreenElement`!).
        tab.attach(to: contentHostView)
        tab.contentView.frame = contentHostView.bounds
        tab.contentView.isHidden = false
        tab.contentView.alphaValue = 1.0
        tab.contentView.layer?.isHidden = false
        tab.setTabActive(true)

        if browserWindowNumber > 0 {
            win.order(.below, relativeTo: browserWindowNumber)
        } else {
            win.orderBack(nil)
        }

        let targetSize = fullScreenTargetFrame.size
        let baselineViewport = tab.viewportHeight
        let started = CACurrentMediaTime()
        var matchedAt: CFTimeInterval?
        var relaidOutAt: CFTimeInterval?

        prepareTimer?.invalidate()
        let timer = Timer(timeInterval: 1.0 / 240.0, repeats: true) { [weak self, weak win] t in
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
            let ready = (matchedAt.map { now - $0 > 0.08 } ?? false)
                && ((relaidOutAt.map { now - $0 > 0.06 } ?? false) || (matchedAt.map { now - $0 > 0.16 } ?? false))
            guard ready || (now - started) > 0.55 else { return }
            t.invalidate()
            self.prepareTimer = nil
            self.dbg("enter prepared in \(Int((now - started)*1000))ms shown=\(shown) target=\(targetSize) matched=\(matchedAt != nil) relaid=\(relaidOutAt != nil)")
            self.launchFullScreenEnter(window: win, tab: tab, token: token)
        }
        RunLoop.main.add(timer, forMode: .common)
        prepareTimer = timer
    }

    /// Exits fullscreen with a smooth GPU shrink back into `sourceScreenRectProvider()` while
    /// macOS slides Desktop 1 (with the untouched browser window) back in from the left.
    /// Keeps `tab` at fullscreen size until the shrink finishes so the live mirror never crops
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
        transitionToken &+= 1

        installExitAnimationLayers(window: win)

        if win.styleMask.contains(.fullScreen) {
            isCustomAnimationActive = true
            win.toggleFullScreen(nil)
        } else {
            finishExitAndClose()
        }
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
        returnTabToBrowserIfNeeded()
        cleanupAnimationLayers()
        if let win = window {
            if win.styleMask.contains(.fullScreen) {
                win.toggleFullScreen(nil)
            }
            win.orderOut(nil)
            win.close()
        }
        onDidFinishExit?()
    }

    // MARK: - Enter / Exit Animation Plumbing

    private func parkContentHostOffscreen() {
        let size = fullScreenTargetFrame.size
        contentHostView.frame = NSRect(x: -10_000, y: 0, width: max(1, size.width), height: max(1, size.height))
        hostedTab?.contentView.frame = contentHostView.bounds
    }

    private func restoreContentHostOnscreen() {
        contentHostView.frame = rootView.bounds
        contentHostView.isHidden = false
        contentHostView.alphaValue = 1.0
        hostedTab?.contentView.frame = contentHostView.bounds
    }

    private func launchFullScreenEnter(window: NSWindow, tab: BrowserTabEngine, token: UInt64) {
        guard transitionToken == token, !isExiting else { return }
        let sourceRect = resolvedSourceScreenRect(for: window)

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        contentHostView.isHidden = false
        contentHostView.alphaValue = 1.0
        installBackdropLayer(opacity: 0.0)
        installMirrorLayer(for: tab, contentSize: fullScreenTargetFrame.size, fitIn: sourceRect, window: window)
        // Park `contentHostView` off-origin (clipped by `rootView.layer.masksToBounds`) instead of
        // hiding it or setting alpha=0, so Chromium keeps its active IOSurface and never flashes white.
        parkContentHostOffscreen()
        window.isOpaque = false
        window.backgroundColor = .clear
        window.hasShadow = false
        window.alphaValue = 1.0
        CATransaction.commit()
        CATransaction.flush()

        dbg("launchFullScreenEnter sourceRect=\(NSStringFromRect(sourceRect)) mirror=\(animationLayer != nil) winFrame=\(NSStringFromRect(window.frame))")
        window.orderFrontRegardless()
        isCustomAnimationActive = true
        window.toggleFullScreen(nil)
    }

    private func installExitAnimationLayers(window: NSWindow) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        restoreContentHostOnscreen()
        installBackdropLayer(opacity: 1.0)
        if let tab = hostedTab {
            installMirrorLayer(for: tab, contentSize: fullScreenTargetFrame.size, fitIn: window.frame, window: window)
        }
        parkContentHostOffscreen()
        CATransaction.commit()
        CATransaction.flush()
    }

    private func installBackdropLayer(opacity: Float) {
        rootView.wantsLayer = true
        guard let rootLayer = rootView.layer else { return }
        backdropLayer?.removeFromSuperlayer()
        let backdrop = CALayer()
        backdrop.actions = ["position": NSNull(), "bounds": NSNull(), "opacity": NSNull(), "hidden": NSNull()]
        backdrop.backgroundColor = NSColor.black.cgColor
        backdrop.frame = rootLayer.bounds
        backdrop.autoresizingMask = [.layerWidthSizable, .layerHeightSizable]
        backdrop.opacity = opacity
        backdrop.zPosition = 900
        rootLayer.addSublayer(backdrop)
        backdropLayer = backdrop
    }

    private func installMirrorLayer(
        for tab: BrowserTabEngine,
        contentSize: NSSize,
        fitIn screenRect: NSRect,
        window: NSWindow
    ) {
        guard let rootLayer = rootView.layer else { return }
        animationLayer?.removeFromSuperlayer()

        let layer: CALayer
        if let mirror = tab.makeLiveContentMirrorLayer() {
            layer = mirror
        } else {
            let fallback = CALayer()
            fallback.backgroundColor = NSColor.black.cgColor
            fallback.contentsGravity = .resizeAspect
            if let surface = tab.currentFrameSurface {
                fallback.contents = surface
            } else if let snap = tab.cachedSnapshot {
                fallback.contents = snap
            }
            layer = fallback
        }
        layer.actions = ["position": NSNull(), "bounds": NSNull(), "opacity": NSNull(), "transform": NSNull()]
        layer.bounds = CGRect(origin: .zero, size: contentSize)
        layer.masksToBounds = true
        layer.zPosition = 901
        rootLayer.addSublayer(layer)
        animationLayer = layer
        placeAnimationLayer(window: window, fitIn: screenRect)
    }

    private func placeAnimationLayer(window: NSWindow, fitIn screenRect: NSRect) {
        guard let layer = animationLayer else { return }
        let localRect = rootView.convert(window.convertFromScreen(screenRect), from: nil)
        let b = layer.bounds.size
        let scale = min(localRect.width / max(1.0, b.width), localRect.height / max(1.0, b.height))
        layer.position = CGPoint(x: localRect.midX, y: localRect.midY)
        layer.transform = CATransform3DMakeScale(scale, scale, 1.0)
    }

    private func animateTransitionLayer(
        window: NSWindow,
        to screenRect: NSRect,
        backdropTo: Float,
        duration: TimeInterval,
        token: UInt64,
        completion: @escaping () -> Void
    ) {
        let animDuration = max(0.28, duration)
        let timing = CAMediaTimingFunction(controlPoints: 0.25, 0.1, 0.25, 1.0)
        CATransaction.begin()
        CATransaction.setAnimationDuration(animDuration)
        CATransaction.setAnimationTimingFunction(timing)
        CATransaction.setCompletionBlock { [weak self] in
            guard let self, self.transitionToken == token else { return }
            completion()
        }
        if let layer = animationLayer {
            let fromPos = layer.position
            let fromTransform = layer.transform
            placeAnimationLayer(window: window, fitIn: screenRect)

            let posAnim = CABasicAnimation(keyPath: "position")
            posAnim.fromValue = NSValue(point: fromPos)
            posAnim.toValue = NSValue(point: layer.position)
            posAnim.duration = animDuration
            posAnim.timingFunction = timing

            let trAnim = CABasicAnimation(keyPath: "transform")
            trAnim.fromValue = NSValue(caTransform3D: fromTransform)
            trAnim.toValue = NSValue(caTransform3D: layer.transform)
            trAnim.duration = animDuration
            trAnim.timingFunction = timing

            layer.add(posAnim, forKey: "sxVideoFSPosition")
            layer.add(trAnim, forKey: "sxVideoFSTransform")
        }
        if let backdrop = backdropLayer, backdrop.opacity != backdropTo {
            let fade = CABasicAnimation(keyPath: "opacity")
            fade.fromValue = backdrop.opacity
            fade.toValue = backdropTo
            fade.duration = backdropTo > 0.5 ? animDuration * 0.72 : animDuration * 0.85
            fade.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
            backdrop.opacity = backdropTo
            backdrop.add(fade, forKey: "sxVideoFSBackdrop")
        }
        CATransaction.commit()
        CATransaction.flush()
    }

    private func cleanupAnimationLayers() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        animationLayer?.removeAllAnimations()
        animationLayer?.removeFromSuperlayer()
        animationLayer = nil
        backdropLayer?.removeAllAnimations()
        backdropLayer?.removeFromSuperlayer()
        backdropLayer = nil
        CATransaction.commit()
    }

    private func returnTabToBrowserIfNeeded() {
        guard !hasReturnedTab, let tab = hostedTab else { return }
        hasReturnedTab = true
        onReturnTabToBrowser?(tab)
    }

    private func finishExitAndClose() {
        isTransitionInFlight = false
        isCustomAnimationActive = false
        returnTabToBrowserIfNeeded()
        cleanupAnimationLayers()
        if let win = window {
            win.orderOut(nil)
            win.close()
        }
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
            let targetH = max(200.0, Foundation.floor(screen.frame.height - screen.safeAreaInsets.top))
            return NSRect(x: screen.frame.minX, y: screen.frame.minY, width: screen.frame.width, height: targetH)
        }
        return screen.frame
    }

    // MARK: - NSWindowDelegate (Custom Space Fullscreen Animations)

    func window(_ window: NSWindow, willUseFullScreenPresentationOptions proposedOptions: NSApplication.PresentationOptions) -> NSApplication.PresentationOptions {
        [.fullScreen, .autoHideMenuBar, .autoHideDock]
    }

    func customWindowsToEnterFullScreen(for window: NSWindow, on screen: NSScreen) -> [NSWindow]? {
        dbg("customWindowsToEnterFullScreen active=\(isCustomAnimationActive) hasLayer=\(animationLayer != nil)")
        guard isCustomAnimationActive, animationLayer != nil else { return nil }
        return [window]
    }

    func customWindowsToExitFullScreen(for window: NSWindow) -> [NSWindow]? {
        dbg("customWindowsToExitFullScreen active=\(isCustomAnimationActive) hasLayer=\(animationLayer != nil)")
        guard isCustomAnimationActive, animationLayer != nil else { return nil }
        return [window]
    }

    func window(_ window: NSWindow, startCustomAnimationToEnterFullScreenOn screen: NSScreen, withDuration duration: TimeInterval) {
        dbg("startCustomEnter duration=\(duration) winFrame=\(NSStringFromRect(window.frame)) screen=\(NSStringFromRect(screen.frame))")
        let targetFrame = Self.fullScreenFrame(for: screen)
        fullScreenTargetFrame = targetFrame

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        window.isOpaque = false
        window.hasShadow = false
        window.backgroundColor = .clear
        if window.frame != targetFrame {
            window.setFrame(targetFrame, display: true)
            backdropLayer?.frame = rootView.layer?.bounds ?? rootView.bounds
            placeAnimationLayer(window: window, fitIn: resolvedSourceScreenRect(for: window))
        }
        CATransaction.commit()
        CATransaction.flush()

        transitionToken &+= 1
        let token = transitionToken
        animateTransitionLayer(
            window: window,
            to: targetFrame,
            backdropTo: 1.0,
            duration: duration,
            token: token
        ) { [weak self, weak window] in
            guard let self, let window else { return }
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            self.restoreContentHostOnscreen()
            window.isOpaque = true
            window.backgroundColor = .black
            self.cleanupAnimationLayers()
            CATransaction.commit()
            CATransaction.flush()
            window.makeKeyAndOrderFront(nil)
            self.hostedTab?.focusWebContent()
        }
    }

    func window(_ window: NSWindow, startCustomAnimationToExitFullScreenWithDuration duration: TimeInterval) {
        dbg("startCustomExit duration=\(duration) winFrame=\(NSStringFromRect(window.frame))")
        let targetRect = resolvedSourceScreenRect(for: window)
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        window.isOpaque = false
        window.hasShadow = false
        window.backgroundColor = .clear
        backdropLayer?.frame = rootView.layer?.bounds ?? rootView.bounds
        placeAnimationLayer(window: window, fitIn: window.frame)
        CATransaction.commit()
        CATransaction.flush()

        transitionToken &+= 1
        let token = transitionToken
        animateTransitionLayer(
            window: window,
            to: targetRect,
            backdropTo: 0.0,
            duration: duration,
            token: token
        ) { [weak self] in
            self?.finishExitAndClose()
        }
    }

    func windowWillEnterFullScreen(_ notification: Notification) {
        isTransitionInFlight = true
    }

    func windowDidEnterFullScreen(_ notification: Notification) {
        dbg("windowDidEnterFullScreen frame=\(NSStringFromRect(window?.frame ?? .zero)) hasAnimLayer=\(animationLayer != nil)")
        isTransitionInFlight = false
        isCustomAnimationActive = false
        if let win = window {
            if let scr = win.screen {
                Self.observedFullScreenFrames[Self.screenKey(scr)] = win.frame
            }
            fullScreenTargetFrame = win.frame
            if animationLayer == nil {
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                restoreContentHostOnscreen()
                win.isOpaque = true
                win.backgroundColor = .black
                CATransaction.commit()
                win.makeKeyAndOrderFront(nil)
                hostedTab?.focusWebContent()
            }
        }
        if pendingExitAfterEnter {
            pendingExitAfterEnter = false
            beginExit()
        }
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
            isCustomAnimationActive = true
            if let win = window {
                installExitAnimationLayers(window: win)
            }
            onUserInitiatedExit?()
        }
    }

    func windowDidExitFullScreen(_ notification: Notification) {
        isTransitionInFlight = false
        isCustomAnimationActive = false
        if animationLayer == nil {
            finishExitAndClose()
        }
    }

    func windowDidFailToExitFullScreen(_ window: NSWindow) {
        finishExitAndClose()
    }
}
