import AppKit
import CoreImage
import QuartzCore
import ScreenCaptureKit

/// Captures an exact on-screen window sub-rect preserving full HDR/EDR dynamic range (macOS 15+ / 26+).
/// Never prompts for Screen Recording permission: returns `nil` immediately if permission is not already granted.
enum HDRWindowFrameCapture {
    static func capture(
        windowNumber: Int,
        windowFrame: NSRect,
        screenRect: NSRect,
        scale: CGFloat,
        timeout: TimeInterval = 0.14,
        completion: @escaping (CGImage?) -> Void
    ) {
        guard windowNumber > 0, screenRect.width > 4, screenRect.height > 4,
              CGPreflightScreenCaptureAccess() else {
            completion(nil)
            return
        }
        let targetID = CGWindowID(windowNumber)
        let localX = max(0, screenRect.minX - windowFrame.minX)
        let localTopY = max(0, windowFrame.maxY - screenRect.maxY)
        let cropW = min(screenRect.width, max(1, windowFrame.width - localX))
        let cropH = min(screenRect.height, max(1, windowFrame.height - localTopY))
        guard cropW > 4, cropH > 4 else { completion(nil); return }
        let scSourceRect = CGRect(x: localX, y: localTopY, width: cropW, height: cropH)
        let maxW: CGFloat = 2560
        let effScale = min(max(1.0, scale), maxW / cropW)
        let outW = max(2, Int((cropW * effScale).rounded()))
        let outH = max(2, Int((cropH * effScale).rounded()))

        let lock = NSLock()
        var finished = false
        let finishOnce: (CGImage?) -> Void = { img in
            lock.lock()
            if finished { lock.unlock(); return }
            finished = true
            lock.unlock()
            DispatchQueue.main.async { completion(img) }
        }

        DispatchQueue.main.asyncAfter(deadline: .now() + timeout) {
            finishOnce(nil)
        }

        Task.detached(priority: .userInitiated) {
            do {
                let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
                guard let scWin = content.windows.first(where: { $0.windowID == targetID }) else {
                    finishOnce(nil)
                    return
                }
                let maxX = max(0, scWin.frame.width - scSourceRect.minX)
                let maxY = max(0, scWin.frame.height - scSourceRect.minY)
                let clampedRect = CGRect(
                    x: scSourceRect.minX,
                    y: scSourceRect.minY,
                    width: min(scSourceRect.width, maxX),
                    height: min(scSourceRect.height, maxY)
                )
                guard clampedRect.width > 4, clampedRect.height > 4 else {
                    finishOnce(nil)
                    return
                }
                let filter = SCContentFilter(desktopIndependentWindow: scWin)
                let cfg = SCStreamConfiguration()
                cfg.sourceRect = clampedRect
                cfg.width = outW
                cfg.height = outH
                cfg.scalesToFit = true
                cfg.showsCursor = false
                cfg.captureDynamicRange = .hdrLocalDisplay
                let image = try await SCScreenshotManager.captureImage(contentFilter: filter, configuration: cfg)
                finishOnce(image)
            } catch {
                finishOnce(nil)
            }
        }
    }
}

/// Crops an AppKit-coordinate sub-rect (bottom-left origin, in `logicalHostSize` points) from a Chromium
/// `CopyFromSurface` BGRA `IOSurface` into an owned `CGImage`. Works on cross-origin / tainted videos where
/// `<canvas>.toDataURL()` throws `SecurityError`, with zero Screen Recording permission required.
func cropIOSurfaceToCGImage(_ surface: IOSurface, logicalHostSize: CGSize, localAppKitRect: NSRect) -> CGImage? {
    let pw = IOSurfaceGetWidth(surface)
    let ph = IOSurfaceGetHeight(surface)
    guard pw > 4, ph > 4, logicalHostSize.width > 4, logicalHostSize.height > 4,
          IOSurfaceGetBytesPerElement(surface) == 4 else { return nil }
    let sx = CGFloat(pw) / logicalHostSize.width
    let sy = CGFloat(ph) / logicalHostSize.height
    let rawX = Int((localAppKitRect.minX * sx).rounded())
    let rawY = Int(((logicalHostSize.height - localAppKitRect.maxY) * sy).rounded())
    let rawW = Int((localAppKitRect.width * sx).rounded())
    let rawH = Int((localAppKitRect.height * sy).rounded())
    let px = max(0, min(pw - 1, rawX))
    let py = max(0, min(ph - 1, rawY))
    let cw = max(0, min(pw - px, rawW))
    let ch = max(0, min(ph - py, rawH))
    guard cw > 4, ch > 4 else { return nil }

    guard IOSurfaceLock(surface, .readOnly, nil) == kIOReturnSuccess else { return nil }
    defer { IOSurfaceUnlock(surface, .readOnly, nil) }

    let base = IOSurfaceGetBaseAddress(surface)
    let bpr = IOSurfaceGetBytesPerRow(surface)
    let colorSpace: CGColorSpace
    if let plist = IOSurfaceCopyValue(surface, kIOSurfaceColorSpace),
       let parsed = CGColorSpace(propertyListPlist: plist) {
        colorSpace = parsed
    } else {
        colorSpace = CGColorSpace(name: CGColorSpace.sRGB) ?? CGColorSpaceCreateDeviceRGB()
    }
    let bitmapInfo = CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.premultipliedFirst.rawValue
    guard let dstCtx = CGContext(
        data: nil,
        width: cw,
        height: ch,
        bitsPerComponent: 8,
        bytesPerRow: cw * 4,
        space: colorSpace,
        bitmapInfo: bitmapInfo
    ), let dstBase = dstCtx.data else { return nil }

    let srcBytes = base.assumingMemoryBound(to: UInt8.self)
    let dstBytes = dstBase.assumingMemoryBound(to: UInt8.self)
    let copyBytes = cw * 4
    for row in 0..<ch {
        memcpy(dstBytes + row * copyBytes, srcBytes + (py + row) * bpr + px * 4, copyBytes)
    }
    return dstCtx.makeImage()
}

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
        // Esc is ours before the page sees it: the exit then shrinks the live video before Blink leaves fullscreen.
        if event.type == .keyDown, event.keyCode == 53, let onEscapeKeyPressed,
           event.modifierFlags.intersection([.command, .shift, .option, .control]).isEmpty {
            onEscapeKeyPressed()
            return
        }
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

    override func performClose(_ sender: Any?) {
        onEscapeKeyPressed?()
    }

    /// Same-Space mode or user rollover green button: leave video fullscreen cleanly via pre-shrink.
    var onToggleFullScreen: ((Any?) -> Bool)?
    override func toggleFullScreen(_ sender: Any?) {
        if let onToggleFullScreen, onToggleFullScreen(sender) { return }
        super.toggleFullScreen(sender)
    }
}

/// Manages a dedicated macOS Full Screen Space window for HTML5 `<video>` / element fullscreen,
/// matching native macOS Safari's GPU zoom / Space-slide enter and exit transitions.
///
/// Animates `zoomView.layer.sublayerTransform` directly (single live Chromium `CALayerHost` with
/// zero duplicate `CALayerHost` mirrors, zero off-screen parking, and zero post-animation layer
/// swaps) to avoid `CAContext` ownership flicker and white-frame flashes.
/// Zoom container: scales the hosted web view through its layer's `sublayerTransform`. AppKit owns a view's
/// backing-layer `transform` and resets it in display/layout passes (one frame at the unzoomed size showed at the
/// start of the enter zoom, 2026-12-04); it never touches `sublayerTransform`.
private final class FullscreenContentHostView: NSView {
    /// Maps the child's coordinates like a plain affine transform with origin at this view's origin.
    var pinnedTransform: CATransform3D = CATransform3DIdentity {
        didSet { layer?.sublayerTransform = layerTransform(for: pinnedTransform) }
    }
    /// CA applies `sublayerTransform` about the anchor point: conjugate so `t` acts about the origin.
    func layerTransform(for t: CATransform3D) -> CATransform3D {
        guard let l = layer else { return t }
        let ax = l.anchorPoint.x * l.bounds.width, ay = l.anchorPoint.y * l.bounds.height
        if ax == 0 && ay == 0 { return t }
        return CATransform3DConcat(CATransform3DConcat(CATransform3DMakeTranslation(ax, ay, 0), t),
                                   CATransform3DMakeTranslation(-ax, -ay, 0))
    }
    override func layout() {
        super.layout()
        if let l = layer, l.animation(forKey: "sxVideoFSTransform") == nil {
            l.sublayerTransform = layerTransform(for: pinnedTransform)
        }
    }
}

final class HTMLVideoFullscreenWindowController: NSWindowController, NSWindowDelegate {

    private static let transformAnimKey = "sxVideoFSTransform"
    private static let backdropAnimKey = "sxVideoFSBackdrop"

    private let rootView = NSView()
    private let backdropView = NSView()
    private let zoomView = FullscreenContentHostView()
    private let contentHostView = NSView()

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
    private let enterStillLayer = CALayer()
    private var latestStill: (image: CGImage, isHDR: Bool, at: CFTimeInterval)?
    private var stillWaiter: ((CGImage?) -> Void)?
    private var taintedStillHandler: (() -> Void)?
    private var didPreZoomEnter = false
    private var didPreShrinkExit = false
    private static let preZoomEnterDuration: TimeInterval = 0.38
    private static let revealFadeDuration: TimeInterval = 0.14

    // Enter paint gate: a web view moved into this window shows Chromium's blank (white) surface until the page
    // paints there; a size match is not a paint. With a captured HDR/SDR still, we freeze the video image during
    // the entire enter animation while audio keeps playing, then reveal the live video and fade away the still.
    private var enterPaintedAt: CFTimeInterval?
    private var enterStillCovering = false
    private var isFadingOutEnterStill = false

    private static let debugEnabled = ProcessInfo.processInfo.environment["SAFARIUM_FS_DEBUG"] == "1"

    // Same-Space mode (opt-in, SAFARIUM_FS_SAME_SPACE=1; the user prefers the native Space, 2026-12-04): the video window covers the screen in the CURRENT Space (menu bar and Dock
    // auto-hidden while it is up) and both zooms are our own animations over the live browser window. A macOS
    // Space switch froze the fullscreen Space ~0.7 s on exit and hard-cut on SDR video, and its timing isn't ours
    // to control.
    private let sameSpace = ProcessInfo.processInfo.environment["SAFARIUM_FS_SAME_SPACE"] == "1"
    private static let sameSpaceEnterDuration: TimeInterval = 0.5
    private static let sameSpaceExitDuration: TimeInterval = 0.38
    /// Same-Space: true from the end of the enter zoom until the exit starts.
    private var isPresented = false
    private var savedPresentationOptions: NSApplication.PresentationOptions?

    private var isShownFullScreen: Bool {
        sameSpace ? isPresented : (window?.styleMask.contains(.fullScreen) ?? false)
    }

    /// Where the video content sits, in `rootView` coordinates: the whole window in a native fullscreen Space;
    /// in same-Space mode the window covers the whole screen and the content stays below the notch, like
    /// AppKit's fullscreen frame (the strip around the notch is black).
    private func contentRectInRoot() -> NSRect {
        guard let win = window else { return rootView.bounds }
        return rootView.convert(win.convertFromScreen(fullScreenTargetFrame), from: nil)
    }

    private func applyFullscreenPresentationOptions() {
        guard sameSpace, savedPresentationOptions == nil else { return }
        let current = NSApp.presentationOptions
        // Inside a fullscreen browser window's Space they are already hidden (and can't be changed there).
        guard !current.contains(.fullScreen) else { return }
        var opts = current
        if !opts.contains(.hideDock) { opts.insert(.autoHideDock) }
        if !opts.contains(.hideMenuBar) { opts.insert(.autoHideMenuBar) }
        savedPresentationOptions = current
        NSApp.presentationOptions = opts
    }

    private func restorePresentationOptions() {
        guard let saved = savedPresentationOptions else { return }
        savedPresentationOptions = nil
        NSApp.presentationOptions = saved
    }
    private func dbg(_ msg: String) {
        guard Self.debugEnabled else { return }
        fputs(String(format: "[vfs %.3f] %@\n", CACurrentMediaTime(), msg), stderr)
    }

    /// The source rect is the video's displayed picture (not a container): scale the fullscreen content so its
    /// centered, aspect-fitted video lands exactly on that rect (letterbox bars overhang it) instead of fitting
    /// the whole screen inside it, which left the video smaller than the in-page one at hand-over.
    var fillsSourceRect = false

    /// Intrinsic video aspect ratio (`videoWidth / videoHeight`) when known; keeps fullscreen picture geometry
    /// exact even when the in-page video rect was partially clipped offscreen or styled with `object-fit: cover`.
    var videoAspectRatio: CGFloat?

    /// The browser window the video came from (its page shows the placeholder while the tab is here).
    weak var browserWindow: NSWindow?

    /// Latest captured still of the video (native HDR capture preferred; SDR canvas fallback never overwrites HDR).
    func receiveVideoStill(_ image: CGImage, isHDR: Bool = false) {
        if let existing = latestStill, existing.isHDR && !isHDR && (CACurrentMediaTime() - existing.at) < 2.0 {
            return
        }
        latestStill = (image, isHDR, CACurrentMediaTime())
        taintedStillHandler = nil
        if let waiter = stillWaiter {
            stillWaiter = nil
            waiter(image)
        }
    }

    /// Called when JS canvas capture fails on a cross-origin/tainted video so exit immediately triggers CopyFromSurface.
    func noteFallbackStillTainted() {
        let handler = taintedStillHandler
        taintedStillHandler = nil
        handler?()
    }

    private func configureDynamicRange(of layer: CALayer, isHDR: Bool) {
        layer.contentsFormat = isHDR ? .RGBA16Float : .RGBA8Uint
        if #available(macOS 14.0, *) {
            layer.preferredDynamicRange = isHDR ? .high : .standard
        }
    }

    /// The page signalled (double rAF) that it painted at the fullscreen size in this window.
    func notePagePaintedAtFullscreenSize() {
        guard enterPaintedAt == nil, !isExiting else { return }
        enterPaintedAt = CACurrentMediaTime()
        dbg("enter paint signal (finalized=\(didFinalizeEnter) animDone=\(enterAnimationFinished) stillCovering=\(enterStillCovering))")
        if enterStillCovering && didFinalizeEnter {
            // Wait 1 frame after double-rAF so Chromium's live playing video is composited before we fade the still.
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.017) { [weak self] in
                self?.revealLiveContentAfterEnterStill()
            }
        }
    }

    /// Reveals the playing live video underneath the frozen captured frame, then fades away the captured frame.
    private func revealLiveContentAfterEnterStill() {
        guard enterStillCovering, !isFadingOutEnterStill, !isExiting else { return }
        isFadingOutEnterStill = true
        let token = transitionToken
        dbg("enter still -> reveal live video + fade out still")
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        contentHostView.layer?.opacity = 1.0
        CATransaction.commit()
        CATransaction.flush()

        // Give the live video 1 frame (~17 ms) to present cleanly behind the frozen frame before fading it away.
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.017) { [weak self] in
            guard let self, self.transitionToken == token, self.enterStillCovering, !self.isExiting else { return }
            CATransaction.begin()
            CATransaction.setAnimationDuration(Self.revealFadeDuration)
            CATransaction.setAnimationTimingFunction(CAMediaTimingFunction(name: .easeOut))
            CATransaction.setCompletionBlock { [weak self] in
                guard let self, self.transitionToken == token, !self.isExiting else { return }
                self.enterStillCovering = false
                self.isFadingOutEnterStill = false
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                self.enterStillLayer.removeAllAnimations()
                self.enterStillLayer.isHidden = true
                self.enterStillLayer.opacity = 1.0
                self.enterStillLayer.contents = nil
                CATransaction.commit()
            }
            let fade = CABasicAnimation(keyPath: "opacity")
            fade.preferFullRefreshRate()
            fade.fromValue = 1.0
            fade.toValue = 0.0
            fade.duration = Self.revealFadeDuration
            fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
            fade.fillMode = .forwards
            fade.isRemovedOnCompletion = false
            self.enterStillLayer.opacity = 0.0
            self.enterStillLayer.add(fade, forKey: "sxEnterStillFade")
            CATransaction.commit()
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

    /// Called when the exit shrink starts with the browser window right behind: from then until `hideExitOverlay`
    /// this window's still is the only picture of the video. macOS slides the browser window in with the desktop
    /// under it, so a second still in the browser window's placeholder showed as a sliding double image.
    var onExitStillAnchored: (() -> Void)?
    /// Same-Space: the exit still has landed on the source rect; the placeholder may show the still again, so the
    /// window can go without a black frame in between.
    var onExitStillLanded: (() -> Void)?

    /// Same-Space live exit (Esc / ^⌘F): the shrink starts while the page is still fullscreen; the shell should
    /// start the page's still stream so the placeholder has the current picture when the live view leaves.
    var onWillStartLiveExit: (() -> Void)?

    /// Called when exit captures an HDR frame so the browser window's placeholder displays the identical HDR image.
    var onExitHDRStillCaptured: ((CGImage, Bool) -> Void)?
    /// Called when native HDR window capture is unavailable and a single-shot JS fallback frame is needed.
    var onRequestFallbackExitStill: (() -> Void)?

    /// Called once the enter has settled (fullscreen, live, focused).
    var onDidFinishEnter: (() -> Void)?

    /// Called right before the enter zoom makes this window visible.
    var onWillStartEnterZoom: (() -> Void)?

    /// Called when the user exits macOS Full Screen directly (e.g., Mission Control, ^⌘F, or Esc).
    var onUserInitiatedExit: (() -> Void)?
    /// Called right when exit starts (while the live view is hidden behind the frozen still) so the shell can
    /// pre-size the tab to its windowed size BEFORE the macOS Space slide begins (zero relayout during Space slide).
    var onPrepareTabForWindowedReturn: ((BrowserTabEngine) -> Void)?
    /// Called to return the hosted tab back to its owning browser window's `webContentHost`.
    var onReturnTabToBrowser: ((BrowserTabEngine) -> Void)?
    /// Called once the exit transition has completely finished and this window has closed.
    var onDidFinishExit: (() -> Void)?

    var isCurrentlyFullScreenOrTransitioning: Bool {
        guard let win = window else { return false }
        return isTransitionInFlight || isShownFullScreen || prepareTimer != nil || (sameSpace && win.isVisible)
    }

    init(screen: NSScreen) {
        let nativeSpace = ProcessInfo.processInfo.environment["SAFARIUM_FS_SAME_SPACE"] != "1"
        let initialFrame = Self.fullScreenFrame(for: screen)
        let initialWindowFrame = nativeSpace ? initialFrame : screen.frame
        let win = HTMLVideoFullscreenWindow(
            contentRect: initialWindowFrame,
            styleMask: nativeSpace ? [.titled, .closable, .resizable, .fullSizeContentView] : [.borderless],
            backing: .buffered,
            defer: false,
            screen: screen
        )
        win.appearance = NSAppearance(named: .darkAqua)
        win.title = BrowserSettings.shared.effectiveAppDisplayName
        win.titleVisibility = .hidden
        win.titlebarAppearsTransparent = true
        win.titlebarSeparatorStyle = .none
        win.standardWindowButton(.closeButton)?.isHidden = true
        win.standardWindowButton(.miniaturizeButton)?.isHidden = true
        win.standardWindowButton(.zoomButton)?.isHidden = true
        win.standardWindowButton(.closeButton)?.superview?.isHidden = true
        // Same-Space: auxiliary so it can also show over a browser window in its own fullscreen Space.
        win.collectionBehavior = nativeSpace ? [.fullScreenPrimary] : [.fullScreenAuxiliary]
        win.backgroundColor = .clear
        win.isOpaque = false
        win.hasShadow = false
        // No AppKit open/close scale animation (seen in CGWindowList on order-in and close, 2026-12-04).
        win.animationBehavior = .none
        win.isRestorable = false
        win.isReleasedWhenClosed = false
        win.acceptsMouseMovedEvents = true
        win.level = .normal

        super.init(window: win)
        win.delegate = self
        win.eventInterceptor = { [weak self, weak win] event in
            guard let self, let win else { return false }
            if event.type == .gesture {
                self.videoZoom.handleTouchEvent(event)
                return false
            }
            guard [.magnify, .smartMagnify, .scrollWheel].contains(event.type) else {
                return false
            }
            if event.type != .scrollWheel {
                self.dbg("zoom event type=\(event.type.rawValue) video=\(self.fillsSourceRect) entered=\(self.didFinalizeEnter) exiting=\(self.isExiting) transition=\(self.isTransitionInFlight) fs=\(self.isShownFullScreen)")
            }
            guard self.fillsSourceRect, self.didFinalizeEnter, !self.isExiting, !self.isTransitionInFlight,
                  self.isShownFullScreen else { return false }
            return self.videoZoom.handle(event, in: win)
        }
        win.onEscapeKeyPressed = { [weak self] in
            self?.userRequestedExit()
        }
        win.onToggleFullScreen = { [weak self] sender in
            if !nativeSpace {
                self?.userRequestedExit()
                return true
            }
            if sender != nil, let self, self.isShownFullScreen, !self.isExiting {
                self.userRequestedExit()
                return true
            }
            return false
        }

        rootView.wantsLayer = true
        rootView.allowedTouchTypes = [.indirect]
        rootView.layer?.masksToBounds = false
        rootView.layer?.backgroundColor = NSColor.clear.cgColor
        rootView.frame = NSRect(origin: .zero, size: initialWindowFrame.size)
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
        zoomView.wantsLayer = true
        zoomView.allowedTouchTypes = [.indirect]
        zoomView.frame = NSRect(x: initialFrame.minX - initialWindowFrame.minX, y: initialFrame.minY - initialWindowFrame.minY,
                                width: initialFrame.width, height: initialFrame.height)
        zoomView.autoresizingMask = [.width, .height]
        zoomView.layer?.masksToBounds = false
        zoomView.layer?.actions = ["sublayerTransform": NSNull(), "bounds": NSNull(), "position": NSNull()]
        rootView.addSubview(zoomView)

        contentHostView.wantsLayer = true
        contentHostView.allowedTouchTypes = [.indirect]
        contentHostView.frame = zoomView.bounds
        contentHostView.autoresizingMask = [.width, .height]
        contentHostView.isHidden = false
        contentHostView.alphaValue = 1.0
        contentHostView.layer?.masksToBounds = false
        contentHostView.layer?.actions = ["transform": NSNull(), "bounds": NSNull(), "position": NSNull()]
        zoomView.addSubview(contentHostView)

        // Frozen enter still sits inside `zoomView.layer` at the fullscreen aspect-fit video rect so
        // `zoomView.layer.sublayerTransform` zooms it smoothly at 120 Hz from `sourceRect` -> fullscreen.
        enterStillLayer.isHidden = true
        enterStillLayer.contentsGravity = .resizeAspectFill
        enterStillLayer.contentsFormat = .RGBA16Float
        if #available(macOS 14.0, *) {
            enterStillLayer.preferredDynamicRange = .high
        }
        enterStillLayer.masksToBounds = true
        enterStillLayer.backgroundColor = NSColor.black.cgColor
        enterStillLayer.zPosition = 100
        enterStillLayer.actions = ["position": NSNull(), "bounds": NSNull(), "contents": NSNull(),
                                   "hidden": NSNull(), "opacity": NSNull()]
        zoomView.layer?.addSublayer(enterStillLayer)

        exitStillLayer.isHidden = true
        exitStillLayer.contentsGravity = .resizeAspectFill
        exitStillLayer.contentsFormat = .RGBA16Float
        if #available(macOS 14.0, *) {
            exitStillLayer.preferredDynamicRange = .high
        }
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
        self.didPreZoomEnter = false
        self.didPreShrinkExit = false
        self.enterPaintedAt = nil
        self.enterStillCovering = false
        self.isFadingOutEnterStill = false
        self.isPresented = false
        self.fullScreenTargetFrame = Self.fullScreenFrame(for: screen)
        let windowFrame = sameSpace ? screen.frame : fullScreenTargetFrame

        transitionToken &+= 1
        let token = transitionToken

        win.isOpaque = false
        win.backgroundColor = .clear
        win.hasShadow = false
        if win.frame != windowFrame {
            win.setFrame(windowFrame, display: false)
        }
        zoomView.frame = contentRectInRoot()
        contentHostView.frame = zoomView.bounds
        let initialSourceRect = resolvedSourceScreenRect(for: win)
        let initialTransform = transformForFittingContent(in: initialSourceRect, window: win)

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        backdropView.isHidden = false
        backdropView.layer?.removeAllAnimations()
        backdropView.layer?.opacity = 0.0
        contentHostView.layer?.removeAllAnimations()
        zoomView.layer?.removeAllAnimations()
        zoomView.pinnedTransform = initialTransform
        contentHostView.isHidden = false
        contentHostView.alphaValue = 1.0
        // Order `win` above `browserWindow` with `alphaValue = 0.01` during prep:
        // macOS treats it as un-occluded so Chromium composites live fullscreen video frames
        // (preventing a solid-black zoom), while keeping the intermediate resize invisible
        // until `#movie_player` has actually laid out at fullscreen dimensions.
        win.alphaValue = 0.01
        CATransaction.commit()

        // Order `win` on screen at 0.01 alpha BEFORE reparenting `tab` so Chromium's view transfers
        // atomically from one visible on-screen window to another without firing visibilitychange:hidden.
        if browserWindowNumber > 0 {
            win.order(.above, relativeTo: browserWindowNumber)
        } else {
            win.orderFrontRegardless()
        }

        // Reparent directly without `detachFromParentView()` (which calls `SetFocus(false)` and causes
        // Chromium to drop `document.fullscreenElement`!).
        tab.attach(to: contentHostView)
        tab.contentView.frame = contentHostView.bounds
        tab.contentView.isHidden = false
        tab.contentView.alphaValue = 1.0
        tab.contentView.layer?.isHidden = false
        tab.setTabActive(true)

        let targetSize = fullScreenTargetFrame.size
        tab.executeJavaScript("window.__sxFsNotifyPainted && window.__sxFsNotifyPainted(\(Int(targetSize.width)), true);")
        // With a captured still ready, freeze the video image immediately and launch the enter animation without
        // waiting for Blink to finish laying out at fullscreen size; the live video paints invisibly underneath
        // while audio keeps playing, then fades in once both the zoom and fullscreen paint have settled.
        if latestStill != nil && fillsSourceRect {
            dbg("enter launching immediately with captured still (hdr=\(latestStill?.isHDR == true))")
            DispatchQueue.main.async { [weak self, weak win] in
                guard let self, let win, self.transitionToken == token, !self.isExiting else { return }
                self.launchFullScreenEnter(window: win, token: token)
            }
            return
        }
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
            // Painted at the fullscreen size (+2 frames for the rAF-to-screen lag) is the only real readiness.
            let painted = matchedAt != nil && (self.enterPaintedAt.map { now - $0 >= 0.034 } ?? false)
            if Self.debugEnabled {
                self.dbg(String(format: "enter prep t=%.0f shown=%.0fx%.0f matched=%d relaid=%d painted=%d occl=%d",
                                (now - started) * 1000, shown.width, shown.height, matchedAt != nil ? 1 : 0,
                                relaidOutAt != nil ? 1 : 0, self.enterPaintedAt != nil ? 1 : 0,
                                win.occlusionState.contains(.visible) ? 1 : 0))
            }
            // Without a still to cover with, wait longer for the paint (a white zoom is the worst outcome).
            let limit = self.latestStill != nil ? 0.45 : 0.9
            guard painted || (now - started) > limit else { return }
            t.invalidate()
            self.prepareTimer = nil
            self.dbg("enter prepared in \(Int((now - started)*1000))ms shown=\(shown) target=\(targetSize) matched=\(matchedAt != nil) relaid=\(relaidOutAt != nil) painted=\(painted)")
            self.launchFullScreenEnter(window: win, token: token)
        }
        RunLoop.main.add(timer, forMode: .common)
        prepareTimer = timer
    }

    /// Computes the aspect-fitted video picture rect inside `contentRectInRoot()` so exit capture crops cleanly
    /// to the video image without black letterbox bars.
    private func fullscreenVideoPictureRectInRoot(window win: NSWindow, aspectRatioHint: CGFloat? = nil) -> NSRect {
        let bounds = contentRectInRoot()
        let ar: CGFloat
        if let hint = aspectRatioHint, hint > 0.2, hint < 6.0 {
            ar = hint
        } else if let known = videoAspectRatio, known > 0.2, known < 6.0 {
            ar = known
        } else if fillsSourceRect {
            let src = resolvedSourceScreenRect(for: win)
            ar = src.height > 1 ? (src.width / src.height) : (bounds.width / max(1, bounds.height))
        } else if let s = latestStill?.image, s.height > 0 {
            ar = CGFloat(s.width) / CGFloat(s.height)
        } else {
            ar = bounds.width / max(1, bounds.height)
        }
        let fitH = min(bounds.height, bounds.width / max(0.2, ar))
        let fitW = fitH * ar
        return NSRect(x: bounds.midX - fitW / 2, y: bounds.midY - fitH / 2, width: fitW, height: fitH)
    }

    /// Esc / ^⌘F in this window: capture the last HDR frame of the live fullscreen video FIRST (while still
    /// fullscreen), freeze the video image (audio keeps playing), then tell Blink to exit fullscreen and play
    /// the shrink animation with the frozen HDR frame.
    private func userRequestedExit() {
        guard !isExiting else { return }
        if isShownFullScreen, !isTransitionInFlight, prepareTimer == nil, window != nil {
            captureAndBeginFrozenExit(aspectRatioHint: nil) { [weak self] in
                self?.onUserInitiatedExit?()
            }
            return
        }
        onUserInitiatedExit?()
        beginExit()
    }

    /// Page-initiated exit (e.g. clicking YouTube's fullscreen button): `document.exitFullscreen()` is paused briefly
    /// (~15-25 ms) so we capture the untouched live HDR fullscreen frame and freeze it BEFORE Blink relays out the
    /// watch page, then release Blink to exit underneath while the frozen HDR frame shrinks back to the page.
    func beginDeferredPageExit(videoSize: NSSize, proceedBlinkExit: @escaping () -> Void) {
        guard !isExiting else {
            proceedBlinkExit()
            return
        }
        guard isShownFullScreen, !isTransitionInFlight, prepareTimer == nil, window != nil else {
            proceedBlinkExit()
            return
        }
        let hint: CGFloat? = (videoSize.width > 1 && videoSize.height > 1) ? (videoSize.width / videoSize.height) : nil
        captureAndBeginFrozenExit(aspectRatioHint: hint, afterFreeze: proceedBlinkExit)
    }

    private func captureAndBeginFrozenExit(aspectRatioHint: CGFloat?, afterFreeze: @escaping () -> Void) {
        guard let win = window, !isExiting else {
            afterFreeze()
            return
        }
        isExiting = true
        setFullScreenTitlebarControlsVisible(false)
        isFadingOutEnterStill = false
        videoZoom.reset()
        didStartCustomExitAnimation = false
        exitAnimationFinished = false
        didExitFullScreenReceived = false
        transitionToken &+= 1
        let token = transitionToken

        let fromRoot = fullscreenVideoPictureRectInRoot(window: win, aspectRatioHint: aspectRatioHint)
        let fromScreen = win.convertToScreen(rootView.convert(fromRoot, to: nil))
        let scale = win.backingScaleFactor
        let started = CACurrentMediaTime()

        let freezeAndShrink: (CGImage?, Bool) -> Void = { [weak self, weak win] captured, isHDR in
            guard let self, let win, self.transitionToken == token, self.isExiting else {
                afterFreeze()
                return
            }
            let still = captured ?? self.latestStill?.image
            let stillIsHDR = captured != nil ? isHDR : (self.latestStill?.isHDR ?? false)
            self.dbg("exit capture done in \(Int((CACurrentMediaTime() - started) * 1000))ms got=\(captured != nil) hdr=\(stillIsHDR)")
            if let still {
                self.latestStill = (still, stillIsHDR, CACurrentMediaTime())
                self.onExitHDRStillCaptured?(still, stillIsHDR)
                // Freeze the video image immediately over the live view BEFORE Blink exits fullscreen.
                // Audio keeps playing continuously underneath.
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                self.configureDynamicRange(of: self.exitStillLayer, isHDR: stillIsHDR)
                self.exitStillLayer.removeAllAnimations()
                self.exitStillLayer.contents = still
                self.exitStillLayer.frame = fromRoot
                self.exitStillLayer.opacity = 1.0
                self.exitStillLayer.isHidden = false
                self.enterStillLayer.removeAllAnimations()
                self.enterStillLayer.isHidden = true
                self.enterStillLayer.opacity = 1.0
                self.contentHostView.layer?.opacity = 0.0
                CATransaction.commit()
                CATransaction.flush()
                afterFreeze()
                // Pre-size the hidden tab to its windowed dimensions NOW (during the 0.34s shrink, BEFORE the
                // macOS Space slide) so Blink finishes YouTube's windowed relayout before WindowServer slides Spaces.
                if let tab = self.hostedTab {
                    self.onPrepareTabForWindowedReturn?(tab)
                }
                self.preShrinkExit(window: win, still: still, token: token)
            } else {
                afterFreeze()
                if self.sameSpace {
                    self.sameSpaceLiveExit(window: win, token: token)
                } else {
                    self.prepareExitTransitionState()
                    self.isCustomAnimationActive = true
                    win.toggleFullScreen(nil)
                }
            }
        }

        // Fast native HDR capture from the live fullscreen window; falls back to single-shot JS still if unavailable.
        HDRWindowFrameCapture.capture(
            windowNumber: win.windowNumber,
            windowFrame: win.frame,
            screenRect: fromScreen,
            scale: scale,
            timeout: 0.11
        ) { [weak self] hdrImage in
            guard let self, self.transitionToken == token, self.isExiting else {
                afterFreeze()
                return
            }
            if let hdrImage {
                freezeAndShrink(hdrImage, true)
                return
            }
            // Fallback 1: single-shot JS canvas grab (fast ~5 ms for same-origin videos).
            // Fallback 2: Chromium Viz `CopyFromSurface` cropped to the fullscreen video rect (works on 100% of
            // cross-origin / tainted videos such as samplelib.com/sample-video.html, Vimeo, CDNs, etc.).
            var fired = false
            let finishFallback: (CGImage?) -> Void = { img in
                guard !fired else { return }
                fired = true
                self.stillWaiter = nil
                self.taintedStillHandler = nil
                freezeAndShrink(img, false)
            }
            var surfaceStarted = false
            let triggerSurfaceFallback: () -> Void = { [weak self] in
                guard let self, !fired, !surfaceStarted, self.transitionToken == token, self.isExiting else { return }
                surfaceStarted = true
                guard let tab = self.hostedTab else {
                    finishFallback(nil)
                    return
                }
                let hostBounds = self.contentHostView.bounds
                let localCrop = NSRect(
                    x: fromRoot.minX - self.zoomView.frame.minX,
                    y: fromRoot.minY - self.zoomView.frame.minY,
                    width: fromRoot.width,
                    height: fromRoot.height
                )
                self.dbg("exit fallback -> CopyFromSurface crop=\(NSStringFromRect(localCrop)) host=\(NSStringFromSize(hostBounds.size))")
                tab.refreshCurrentFrame { surface, _ in
                    let cropped = surface.flatMap {
                        cropIOSurfaceToCGImage($0, logicalHostSize: hostBounds.size, localAppKitRect: localCrop)
                    }
                    finishFallback(cropped)
                }
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.30) {
                    finishFallback(nil)
                }
            }
            self.stillWaiter = finishFallback
            self.taintedStillHandler = triggerSurfaceFallback
            self.onRequestFallbackExitStill?()
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.08) {
                triggerSurfaceFallback()
            }
        }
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
        if isTransitionInFlight && !isShownFullScreen {
            pendingExitAfterEnter = true
            return
        }
        isExiting = true
        setFullScreenTitlebarControlsVisible(false)
        // The exit shrinks a still of the whole frame: drop the zoom first so the picture doesn't jump.
        videoZoom.reset()
        didStartCustomExitAnimation = false
        exitAnimationFinished = false
        didExitFullScreenReceived = false
        transitionToken &+= 1

        guard isShownFullScreen else {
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
            } else if self.sameSpace {
                self.sameSpaceLiveExit(window: win, token: token)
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
        let bounds = contentRectInRoot()
        let iw = CGFloat(still.width), ih = CGFloat(still.height)
        let fit = min(bounds.width / max(1, iw), bounds.height / max(1, ih))
        let from = NSRect(x: bounds.midX - iw * fit / 2, y: bounds.midY - ih * fit / 2, width: iw * fit, height: ih * fit)
        let to = rootView.convert(win.convertFromScreen(resolvedSourceScreenRect(for: win)), from: nil)
        dbg("pre-shrink exit from=\(NSStringFromRect(from)) to=\(NSStringFromRect(to))")
        didPreShrinkExit = true
        // In separate-Space mode, do NOT mutate `browserWindow.collectionBehavior` (`canJoinAllSpaces`):
        // toggling Space membership forces WindowServer to tear down & re-register the browser window mid-exit,
        // causing visible Space-slide stutter and a ~500 ms stall at `windowDidExitFullScreen`.
        let showsBrowserBehind: Bool
        if sameSpace {
            isPresented = false
            if ProcessInfo.processInfo.environment["SAFARIUM_FS_RESTORE_LATE"] != "1" { restorePresentationOptions() }
            showsBrowserBehind = browserWindow?.isVisible ?? false
        } else {
            showsBrowserBehind = false
        }
        if showsBrowserBehind { onExitStillAnchored?() }
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        if showsBrowserBehind && !sameSpace {
            win.isOpaque = false
            win.backgroundColor = .clear
        }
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

        let duration = sameSpace ? Self.sameSpaceExitDuration : 0.32
        let timing = CAMediaTimingFunction(controlPoints: 0.25, 0.1, 0.25, 1.0)
        CATransaction.begin()
        CATransaction.setAnimationDuration(duration)
        CATransaction.setAnimationTimingFunction(timing)
        CATransaction.setCompletionBlock { [weak self, weak win] in
            guard let self, let win, self.transitionToken == token, self.isExiting else { return }
            // The animations hold their end values (fillMode forwards); commit them as the model now.
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            self.exitStillLayer.frame = to
            self.exitStillLayer.removeAnimation(forKey: "sxExitPos")
            self.exitStillLayer.removeAnimation(forKey: "sxExitSize")
            if showsBrowserBehind {
                self.backdropView.layer?.opacity = 0.0
                self.backdropView.layer?.removeAnimation(forKey: Self.backdropAnimKey)
            }
            CATransaction.commit()
            if self.sameSpace {
                self.finishSameSpaceExitAfterStillLanded(token: token)
                return
            }
            // Keep zero Chromium reparenting / GPU relayout during the macOS Space exit slide so WindowServer
            // slides Desktop 1 back in smoothly at 120 Hz. Mark the window non-opaque BEFORE `toggleFullScreen`
            // so AppKit composites transparency during `startCustomExit` instead of holding an opaque black sheet.
            // Clear the black backdrop here, inside the fullscreen Space (nothing but black behind it there, so
            // this is invisible): WindowServer slides a snapshot of this window taken as the Space exit starts and
            // ignores our layer changes until the window leaves. Fading the backdrop in `startCustomExit` left the
            // desktop ~88% dark through the whole slide, then it popped to full brightness when the window was
            // ordered out (2026-12-04, presentation opacity logged at 0 while the screen still showed it).
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            win.isOpaque = false
            win.backgroundColor = .clear
            self.backdropView.layer?.removeAnimation(forKey: Self.backdropAnimKey)
            self.backdropView.layer?.opacity = 0.0
            CATransaction.commit()
            CATransaction.flush()
            // Two frames for the cleared window to reach the screen before the Space exit takes its snapshot.
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.034) { [weak self, weak win] in
                guard let self, let win, self.transitionToken == token, self.isExiting else { return }
                self.isCustomAnimationActive = true
                win.toggleFullScreen(nil)
            }
        }
        // Model values stay at the START until the completion: one frame of the end state (still already on the
        // source rect, black gone: the bare browser window) showed before the animations applied in ~half the
        // same-Space runs (2026-12-04). With the start state as model, such a frame repeats the previous one.
        let pos = CABasicAnimation(keyPath: "position")
        pos.preferFullRefreshRate()
        pos.fromValue = NSValue(point: NSPoint(x: from.midX, y: from.midY))
        pos.toValue = NSValue(point: NSPoint(x: to.midX, y: to.midY))
        let size = CABasicAnimation(keyPath: "bounds.size")
        size.preferFullRefreshRate()
        size.fromValue = NSValue(size: from.size)
        size.toValue = NSValue(size: to.size)
        for a in [pos, size] {
            a.fillMode = .forwards
            a.isRemovedOnCompletion = false
        }
        exitStillLayer.add(pos, forKey: "sxExitPos")
        exitStillLayer.add(size, forKey: "sxExitSize")
        if showsBrowserBehind {
            let fade = CABasicAnimation(keyPath: "opacity")
            fade.preferFullRefreshRate()
            fade.fromValue = 1.0
            fade.toValue = 0.0
            fade.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
            fade.fillMode = .forwards
            fade.isRemovedOnCompletion = false
            backdropView.layer?.add(fade, forKey: Self.backdropAnimKey)
        }
        CATransaction.commit()
    }

    /// Same-Space exit end: the still sits on the source rect over the browser window. Let the placeholder show the
    /// same still under it, give that two frames to reach the screen, then go and hand the tab back (it repaints
    /// under the placeholder, which leaves once the page signals its paint).
    private func finishSameSpaceExitAfterStillLanded(token: UInt64) {
        onExitStillLanded?()
        CATransaction.flush()
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.034) { [weak self] in
            guard let self, self.transitionToken == token, self.isExiting else { return }
            self.dbg("same-space exit: still landed, closing")
            self.finishExitAndClose()
        }
    }

    /// Same-Space exit without a still (page script missing): shrink the live view onto the source rect.
    private func sameSpaceLiveExit(window win: NSWindow, token: UInt64) {
        isPresented = false
        restorePresentationOptions()
        prepareExitTransitionState()
        let endTransform = transformForFittingContent(in: resolvedSourceScreenRect(for: win), window: win)
        animateContentTransform(to: endTransform, backdropTo: 0.0, duration: Self.sameSpaceExitDuration + 0.03,
                                token: token) { [weak self] in
            guard let self, self.isExiting else { return }
            self.finishExitAndClose()
        }
    }

    /// Orders the browser window into the current (fullscreen) Space directly behind `win`, the way WebKit's
    /// fullscreen controller does (temporarily joining all Spaces). Returns false when there is none to show.
    private func pullBrowserWindowBehind(_ win: NSWindow) -> Bool {
        guard let bw = browserWindow, bw.isVisible, !bw.isMiniaturized, !bw.styleMask.contains(.fullScreen) else { return false }
        if savedBrowserCollectionBehavior == nil { savedBrowserCollectionBehavior = bw.collectionBehavior }
        // Kept until the exit finishes: restoring it at once left the window on its own Space.
        bw.collectionBehavior = [.canJoinAllSpaces]
        // A window joining all Spaces is drawn above the fullscreen window whatever the order: lift this one a
        // level for the exit (the shrink ran hidden behind the browser window otherwise).
        win.level = .floating
        bw.order(.below, relativeTo: win.windowNumber)
        dbg("browser window pulled behind (onActiveSpace=\(bw.isOnActiveSpace))")
        return true
    }

    private var savedBrowserCollectionBehavior: NSWindow.CollectionBehavior?

    private func restoreBrowserWindowBehavior() {
        window?.level = .normal
        guard let saved = savedBrowserCollectionBehavior else { return }
        savedBrowserCollectionBehavior = nil
        browserWindow?.collectionBehavior = saved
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
        isPresented = false
        restorePresentationOptions()
        restoreBrowserWindowBehavior()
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
        let localRect = zoomView.convert(window.convertFromScreen(screenRect), from: nil)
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
        let localSourceRect = zoomView.convert(window.convertFromScreen(sourceRect), from: nil)
        let startTransform = transformForFittingContent(in: sourceRect, window: window)
        // Freeze the captured video frame (with HDR when available) for the ENTIRE enter animation while audio
        // keeps playing; reveal the live video and fade away the still only after both zoom and paint finish.
        let coverStill: CGImage? = fillsSourceRect ? latestStill?.image : nil
        enterStillCovering = coverStill != nil
        isFadingOutEnterStill = false
        let picRect = fullscreenVideoPictureRectInRoot(window: window)
        let localPicRect = NSRect(x: picRect.minX - zoomView.frame.minX,
                                  y: picRect.minY - zoomView.frame.minY,
                                  width: picRect.width, height: picRect.height)

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        backdropView.isHidden = false
        backdropView.layer?.removeAllAnimations()
        backdropView.layer?.opacity = 0.0
        zoomView.layer?.removeAllAnimations()
        contentHostView.isHidden = false
        contentHostView.alphaValue = 1.0
        if let coverStill {
            // Animate `enterStillLayer` directly from `localSourceRect` -> `localPicRect` (mirroring `preShrinkExit`),
            // keeping `zoomView` at identity so clipped or `object-fit: cover` videos start pixel-exact on the page box
            // without overflowing the toolbar or snapping on live reveal.
            zoomView.pinnedTransform = CATransform3DIdentity
            contentHostView.layer?.opacity = 0.0
            configureDynamicRange(of: enterStillLayer, isHDR: latestStill?.isHDR == true)
            enterStillLayer.removeAllAnimations()
            enterStillLayer.contents = coverStill
            enterStillLayer.opacity = 1.0
            enterStillLayer.frame = localSourceRect
            enterStillLayer.isHidden = false
            exitStillLayer.removeAllAnimations()
            exitStillLayer.isHidden = true
        } else {
            zoomView.pinnedTransform = startTransform
            contentHostView.layer?.opacity = 1.0
            enterStillLayer.isHidden = true
        }
        window.isOpaque = false
        window.backgroundColor = .clear
        window.hasShadow = false
        window.alphaValue = 1.0
        CATransaction.commit()
        CATransaction.flush()

        dbg("launchFullScreenEnter sourceRect=\(NSStringFromRect(sourceRect)) winFrame=\(NSStringFromRect(window.frame)) stillCover=\(coverStill != nil)")
        window.orderFrontRegardless()
        if sameSpace {
            isTransitionInFlight = true
            applyFullscreenPresentationOptions()
            transitionToken &+= 1
            if coverStill != nil {
                runEnterStillZoom(from: localSourceRect, to: localPicRect, duration: Self.sameSpaceEnterDuration) { [weak self] in
                    guard let self else { return }
                    self.isTransitionInFlight = false
                    self.isPresented = true
                    self.didEnterFullScreenReceived = true
                    self.enterAnimationFinished = true
                    self.finalizeEnterIfReady()
                }
            } else {
                runEnterZoom(duration: Self.sameSpaceEnterDuration) { [weak self] in
                    guard let self else { return }
                    self.isTransitionInFlight = false
                    self.isPresented = true
                    self.didEnterFullScreenReceived = true
                    self.enterAnimationFinished = true
                    self.finalizeEnterIfReady()
                }
            }
            return
        }
        // Mirror `preShrinkExit`: run the smooth 120 Hz zoom from `sourceRect` -> fullscreen right here over the
        // live browser window BEFORE `toggleFullScreen`, so every frame of the zoom renders smoothly instead of
        // sitting frozen at `sourceRect` while macOS prepares and slides the Space.
        if coverStill != nil {
            didPreZoomEnter = true
            isTransitionInFlight = true
            transitionToken &+= 1
            let zoomToken = transitionToken
            runEnterStillZoom(from: localSourceRect, to: localPicRect, duration: Self.preZoomEnterDuration) { [weak self, weak window] in
                guard let self, let window, self.transitionToken == zoomToken, !self.isExiting else { return }
                self.enterAnimationFinished = true
                // Keep the static opaque frozen frame up during `toggleFullScreen` (zero GPU/HDR overlay churn
                // during the Space slide), then reveal + fade to the live video immediately at `windowDidEnterFullScreen`.
                self.isCustomAnimationActive = true
                window.toggleFullScreen(nil)
            }
            return
        }
        isCustomAnimationActive = true
        window.toggleFullScreen(nil)
    }

    /// Animates `enterStillLayer` directly from `from` (exact in-page source rect) to `to` (fullscreen picture rect)
    /// while fading the cinema-black backdrop in, mirroring `preShrinkExit`.
    private func runEnterStillZoom(from: NSRect, to: NSRect, duration: TimeInterval, completion: @escaping () -> Void) {
        let token = transitionToken
        let animDuration = max(0.24, duration - 0.03)
        let timing = CAMediaTimingFunction(controlPoints: 0.25, 0.1, 0.25, 1.0)
        CATransaction.begin()
        CATransaction.setAnimationDuration(animDuration)
        CATransaction.setAnimationTimingFunction(timing)
        CATransaction.setCompletionBlock { [weak self] in
            guard let self, self.transitionToken == token, !self.isExiting else { return }
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            self.enterStillLayer.frame = to
            self.enterStillLayer.removeAnimation(forKey: "sxEnterPos")
            self.enterStillLayer.removeAnimation(forKey: "sxEnterSize")
            if let backdropLayer = self.backdropView.layer {
                backdropLayer.removeAnimation(forKey: Self.backdropAnimKey)
                backdropLayer.opacity = 1.0
            }
            CATransaction.commit()
            completion()
        }
        let pos = CABasicAnimation(keyPath: "position")
        pos.preferFullRefreshRate()
        pos.fromValue = NSValue(point: NSPoint(x: from.midX, y: from.midY))
        pos.toValue = NSValue(point: NSPoint(x: to.midX, y: to.midY))
        let size = CABasicAnimation(keyPath: "bounds.size")
        size.preferFullRefreshRate()
        size.fromValue = NSValue(size: from.size)
        size.toValue = NSValue(size: to.size)
        for a in [pos, size] {
            a.duration = animDuration
            a.timingFunction = timing
            a.fillMode = .forwards
            a.isRemovedOnCompletion = false
        }
        enterStillLayer.add(pos, forKey: "sxEnterPos")
        enterStillLayer.add(size, forKey: "sxEnterSize")
        if let backdropLayer = backdropView.layer {
            let fade = CABasicAnimation(keyPath: "opacity")
            fade.preferFullRefreshRate()
            fade.fromValue = backdropLayer.presentation()?.opacity ?? backdropLayer.opacity
            fade.toValue = Float(1.0)
            fade.duration = animDuration * 0.72
            fade.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
            fade.fillMode = .forwards
            fade.isRemovedOnCompletion = false
            backdropLayer.add(fade, forKey: Self.backdropAnimKey)
        }
        CATransaction.commit()
    }

    /// The enter zoom: `zoomView` (carrying `enterStillLayer` when frozen, or the live view) scales smoothly
    /// from the source rect to fullscreen while the black backdrop fades in.
    private func runEnterZoom(duration: TimeInterval, completion: @escaping () -> Void) {
        let token = transitionToken
        animateContentTransform(to: CATransform3DIdentity, backdropTo: 1.0, duration: duration, token: token,
                                completion: completion)
    }

    private func prepareExitTransitionState() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        backdropView.isHidden = false
        backdropView.layer?.removeAllAnimations()
        backdropView.layer?.opacity = 1.0
        zoomView.layer?.removeAllAnimations()
        zoomView.pinnedTransform = CATransform3DIdentity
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
            // Commit the end values as the model only now (see preShrinkExit: a frame of the model state could
            // show before the animations applied).
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            self.zoomView.layer?.removeAnimation(forKey: Self.transformAnimKey)
            self.zoomView.pinnedTransform = targetTransform
            if let backdropLayer = self.backdropView.layer, backdropLayer.animation(forKey: Self.backdropAnimKey) != nil {
                backdropLayer.removeAnimation(forKey: Self.backdropAnimKey)
                backdropLayer.opacity = backdropTo
            }
            CATransaction.commit()
            completion()
        }
        if let contentLayer = zoomView.layer {
            let fromTransform = contentLayer.presentation()?.sublayerTransform ?? contentLayer.sublayerTransform
            let anim = CABasicAnimation(keyPath: "sublayerTransform")
            anim.preferFullRefreshRate()
            anim.fromValue = NSValue(caTransform3D: fromTransform)
            anim.toValue = NSValue(caTransform3D: zoomView.layerTransform(for: targetTransform))
            anim.duration = animDuration
            anim.timingFunction = timing
            anim.fillMode = .forwards
            anim.isRemovedOnCompletion = false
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
                backdropLayer.add(fade, forKey: Self.backdropAnimKey)
            }
        }
        CATransaction.commit()
    }

    private func resetLayerAnimations() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        zoomView.layer?.removeAnimation(forKey: Self.transformAnimKey)
        zoomView.pinnedTransform = CATransform3DIdentity
        backdropView.layer?.removeAnimation(forKey: Self.backdropAnimKey)
        enterStillLayer.removeAllAnimations()
        enterStillLayer.isHidden = true
        enterStillLayer.opacity = 1.0
        enterStillLayer.contents = nil
        exitStillLayer.removeAllAnimations()
        exitStillLayer.isHidden = true
        exitStillLayer.opacity = 1.0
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
        zoomView.layer?.removeAnimation(forKey: Self.transformAnimKey)
        zoomView.pinnedTransform = CATransform3DIdentity
        backdropView.layer?.removeAnimation(forKey: Self.backdropAnimKey)
        backdropView.layer?.opacity = 1.0
        if sameSpace {
            // Stays non-opaque with the black backdrop up: flipping `isOpaque` back at the exit start dropped the
            // window for one frame (the browser window flashed through, 2026-12-04).
            backdropView.isHidden = false
        } else {
            backdropView.isHidden = true
            if let win = window {
                win.isOpaque = true
                win.backgroundColor = .black
            }
        }
        CATransaction.commit()
        if enterStillCovering {
            if let paintedAt = enterPaintedAt {
                let wait = max(0, 0.034 - (CACurrentMediaTime() - paintedAt))
                DispatchQueue.main.asyncAfter(deadline: .now() + wait) { [weak self] in self?.revealLiveContentAfterEnterStill() }
            } else {
                // No paint signal (page script missing): don't keep a frozen picture up for long.
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.8) { [weak self] in self?.revealLiveContentAfterEnterStill() }
            }
        }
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
        isPresented = false
        restorePresentationOptions()
        // Hide and order out the fullscreen window FIRST while `zoomView`'s transform
        // is still pinned at `endTransform`, so resetting animations never pops the video back to
        // fullscreen for a frame right before the window disappears.
        // (Returning the tab before ordering out was tried 2026-11-30: Chromium showed white MORE often.)
        // Un-blank the browser window's placeholder (showing the exact same HDR frozen frame) BEFORE ordering out
        // this window so there is zero black gap before the placeholder fades away into the live playing video.
        onExitStillLanded?()
        CATransaction.flush()
        if let win = window {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            win.alphaValue = 0.0
            win.orderOut(nil)
            CATransaction.commit()
            CATransaction.flush()
        }
        restoreBrowserWindowBehavior()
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

    private func setFullScreenTitlebarControlsVisible(_ visible: Bool) {
        guard let win = window, !sameSpace else { return }
        let closeBtn = win.standardWindowButton(.closeButton)
        closeBtn?.superview?.isHidden = !visible
        closeBtn?.isHidden = !visible
        win.standardWindowButton(.miniaturizeButton)?.isHidden = !visible
        win.standardWindowButton(.zoomButton)?.isHidden = !visible
        win.titlebarAppearsTransparent = !visible
        win.titleVisibility = visible ? .visible : .hidden
    }

    func windowShouldClose(_ sender: NSWindow) -> Bool {
        if !isExiting {
            userRequestedExit()
            return false
        }
        return true
    }

    func window(_ window: NSWindow, willUseFullScreenPresentationOptions proposedOptions: NSApplication.PresentationOptions) -> NSApplication.PresentationOptions {
        proposedOptions.union([.fullScreen, .autoHideMenuBar, .autoHideDock, .autoHideToolbar])
            .subtracting([.hideDock, .hideMenuBar])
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
        let targetFrame = Self.fullScreenFrame(for: screen)
        fullScreenTargetFrame = targetFrame
        if didPreZoomEnter {
            // Already smoothly zoomed to fullscreen before `toggleFullScreen`: hold identity on solid black while
            // macOS promotes this window into its dedicated Full Screen Space.
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            window.isOpaque = true
            window.hasShadow = false
            window.backgroundColor = .black
            if window.frame != targetFrame {
                window.setFrame(targetFrame, display: false)
                zoomView.frame = contentRectInRoot()
                contentHostView.frame = zoomView.bounds
                hostedTab?.contentView.frame = contentHostView.bounds
                if enterStillCovering {
                    let picRect = fullscreenVideoPictureRectInRoot(window: window)
                    enterStillLayer.frame = NSRect(x: picRect.minX - zoomView.frame.minX,
                                                   y: picRect.minY - zoomView.frame.minY,
                                                   width: picRect.width, height: picRect.height)
                }
            }
            zoomView.pinnedTransform = CATransform3DIdentity
            backdropView.layer?.opacity = 1.0
            CATransaction.commit()
            enterAnimationFinished = true
            finalizeEnterIfReady()
            return
        }
        enterAnimationFinished = false

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        window.isOpaque = false
        window.hasShadow = false
        window.backgroundColor = .clear
        if window.frame != targetFrame {
            window.setFrame(targetFrame, display: false)
            zoomView.frame = contentRectInRoot()
            contentHostView.frame = zoomView.bounds
            hostedTab?.contentView.frame = contentHostView.bounds
            let srcRect = resolvedSourceScreenRect(for: window)
            zoomView.pinnedTransform = transformForFittingContent(
                in: srcRect,
                window: window
            )
            if enterStillCovering {
                let picRect = fullscreenVideoPictureRectInRoot(window: window)
                enterStillLayer.frame = NSRect(x: picRect.minX - zoomView.frame.minX,
                                               y: picRect.minY - zoomView.frame.minY,
                                               width: picRect.width, height: picRect.height)
            }
        }
        CATransaction.commit()

        transitionToken &+= 1
        runEnterZoom(duration: duration) { [weak self] in
            guard let self else { return }
            self.enterAnimationFinished = true
            self.finalizeEnterIfReady()
        }
    }

    func window(_ window: NSWindow, startCustomAnimationToExitFullScreenWithDuration duration: TimeInterval) {
        dbg("startCustomExit duration=\(duration) winFrame=\(NSStringFromRect(window.frame))")
        if Self.debugEnabled && ProcessInfo.processInfo.environment["SAFARIUM_FS_PROBE"] == "1" {
            // SAFARIUM_FS_DEBUG: sample what the exit actually shows (window + presented content scale).
            let t0 = CACurrentMediaTime()
            Timer.scheduledTimer(withTimeInterval: 0.04, repeats: true) { [weak self, weak window] t in
                guard let self, let window, CACurrentMediaTime() - t0 < 1.2 else { t.invalidate(); return }
                let p = self.zoomView.layer?.presentation()?.sublayerTransform ?? CATransform3DIdentity
                self.dbg(String(format: "exit probe t=%.0f scale=%.3f tx=%.0f ty=%.0f bd=%.2f opaque=%d vis=%d active=%d alpha=%.2f occl=%d key=%d frame=%@",
                                (CACurrentMediaTime() - t0) * 1000, p.m11, p.m41, p.m42,
                                self.backdropView.layer?.presentation()?.opacity ?? -1, window.isOpaque ? 1 : 0, window.isVisible ? 1 : 0,
                                window.isOnActiveSpace ? 1 : 0, window.alphaValue,
                                window.occlusionState.contains(.visible) ? 1 : 0, window.isKeyWindow ? 1 : 0,
                                NSStringFromRect(window.frame)))
            }
        }
        didStartCustomExitAnimation = true
        exitAnimationFinished = false
        if didPreShrinkExit {
            // Already shrunk: fade the black backdrop cleanly to 0 before `windowDidExitFullScreen` so the desktop
            // reveals smoothly behind the anchored frozen video still with zero snap at completion.
            window.isOpaque = false
            window.backgroundColor = .clear
            transitionToken &+= 1
            let token = transitionToken
            let fadeDuration = max(0.22, duration - 0.10)
            CATransaction.begin()
            CATransaction.setAnimationDuration(fadeDuration)
            CATransaction.setAnimationTimingFunction(CAMediaTimingFunction(name: .easeOut))
            CATransaction.setCompletionBlock { [weak self] in
                guard let self, self.transitionToken == token else { return }
                self.exitAnimationFinished = true
                self.finalizeExitIfReady()
            }
            let current = backdropView.layer?.presentation()?.opacity ?? backdropView.layer?.opacity ?? 1.0
            if current > 0.001 {
                let fade = CABasicAnimation(keyPath: "opacity")
                fade.preferFullRefreshRate()
                fade.fromValue = current
                fade.toValue = 0.0
                fade.duration = fadeDuration
                fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
                fade.fillMode = .forwards
                fade.isRemovedOnCompletion = false
                backdropView.layer?.add(fade, forKey: Self.backdropAnimKey)
            }
            backdropView.layer?.opacity = 0.0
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
        zoomView.pinnedTransform = CATransform3DIdentity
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
            if !isExiting {
                if let tabTitle = hostedTab?.title, !tabTitle.isEmpty {
                    win.title = tabTitle
                }
                setFullScreenTitlebarControlsVisible(true)
            }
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
        setFullScreenTitlebarControlsVisible(false)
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

    func windowDidResignKey(_ notification: Notification) {
        videoZoom.endPhysicalGestureIfNeeded()
    }

    func windowDidResignMain(_ notification: Notification) {
        videoZoom.endPhysicalGestureIfNeeded()
    }

    func windowDidFailToExitFullScreen(_ window: NSWindow) {
        finishExitAndClose()
    }
}

/// Native macOS Safari frosted-glass tab placeholder shown in the owning browser tab while its video is
/// playing in a separate Full Screen Space. Displays the live fullscreen video blurred behind a within-window
/// frosted glass surface (`NSVisualEffectView`), and exits fullscreen when clicked.
final class HTMLVideoFullscreenTabOverlayView: NSView {
    var onExitRequested: (() -> Void)?

    private let videoBackdropView = NSView()
    private let effectView = NSVisualEffectView()
    private let titleLabel = NSTextField(labelWithString: "Click to Exit Full Screen")
    private var trackingMouseDown = false

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.masksToBounds = true
        layer?.backgroundColor = NSColor.black.cgColor
        isHidden = true

        // Live fullscreen video backdrop, overscanned slightly so Gaussian blur never darkens the edges.
        videoBackdropView.translatesAutoresizingMaskIntoConstraints = false
        videoBackdropView.wantsLayer = true
        videoBackdropView.layerUsesCoreImageFilters = true
        videoBackdropView.layer?.contentsGravity = .resizeAspectFill
        videoBackdropView.layer?.magnificationFilter = .trilinear
        videoBackdropView.layer?.masksToBounds = true
        videoBackdropView.layer?.backgroundColor = NSColor.black.cgColor
        videoBackdropView.layer?.actions = ["contents": NSNull(), "bounds": NSNull(), "position": NSNull()]
        if let blur = CIFilter(name: "CIGaussianBlur") {
            blur.setValue(36.0, forKey: kCIInputRadiusKey)
            videoBackdropView.layer?.filters = [blur]
        }
        addSubview(videoBackdropView)

        effectView.translatesAutoresizingMaskIntoConstraints = false
        effectView.material = .popover
        effectView.blendingMode = .withinWindow
        effectView.state = .active
        addSubview(effectView)

        titleLabel.translatesAutoresizingMaskIntoConstraints = false
        titleLabel.font = NSFont.systemFont(ofSize: 27, weight: .regular)
        titleLabel.textColor = .secondaryLabelColor
        titleLabel.alignment = .center
        titleLabel.lineBreakMode = .byTruncatingTail
        titleLabel.isSelectable = false
        titleLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        effectView.addSubview(titleLabel)

        let overscan: CGFloat = 64
        NSLayoutConstraint.activate([
            videoBackdropView.leadingAnchor.constraint(equalTo: leadingAnchor, constant: -overscan),
            videoBackdropView.trailingAnchor.constraint(equalTo: trailingAnchor, constant: overscan),
            videoBackdropView.topAnchor.constraint(equalTo: topAnchor, constant: -overscan),
            videoBackdropView.bottomAnchor.constraint(equalTo: bottomAnchor, constant: overscan),

            effectView.leadingAnchor.constraint(equalTo: leadingAnchor),
            effectView.trailingAnchor.constraint(equalTo: trailingAnchor),
            effectView.topAnchor.constraint(equalTo: topAnchor),
            effectView.bottomAnchor.constraint(equalTo: bottomAnchor),

            titleLabel.centerXAnchor.constraint(equalTo: effectView.centerXAnchor),
            titleLabel.centerYAnchor.constraint(equalTo: effectView.centerYAnchor),
            titleLabel.leadingAnchor.constraint(greaterThanOrEqualTo: effectView.leadingAnchor, constant: 24),
            titleLabel.trailingAnchor.constraint(lessThanOrEqualTo: effectView.trailingAnchor, constant: -24)
        ])

        setAccessibilityRole(.button)
        setAccessibilityLabel("Click to Exit Full Screen")
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    func updateVideoFrame(_ image: CGImage?) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        videoBackdropView.layer?.contents = image
        CATransaction.commit()
    }

    func clearVideoFrame() {
        updateVideoFrame(nil)
    }

    override func mouseDown(with event: NSEvent) {
        trackingMouseDown = true
    }

    override func mouseUp(with event: NSEvent) {
        guard trackingMouseDown else { return }
        trackingMouseDown = false
        let pt = convert(event.locationInWindow, from: nil)
        if bounds.contains(pt) {
            onExitRequested?()
        }
    }

    override func scrollWheel(with event: NSEvent) {}
    override func rightMouseDown(with event: NSEvent) {}
    override func otherMouseDown(with event: NSEvent) {}
}
