import AppKit
import QuartzCore

// MARK: - Native macOS 27 Tahoe Extension Popup & Manage Extensions Controller

/// Generates macOS 27 Tahoe's exact extension popover bubble silhouette (22pt continuous rounded body
/// + smooth S-curved top caret centered at `anchorX`, in non-flipped AppKit coordinates where y = 0 is bottom).
enum ExtensionBubbleGeometry {
    static let cornerRadius: CGFloat = 22.0
    static let arrowHeight: CGFloat = 11.0
    static let arrowHalfWidth: CGFloat = 13.5

    static func clampedAnchorX(_ anchorX: CGFloat, width: CGFloat) -> CGFloat {
        let minX = cornerRadius + arrowHalfWidth + 4.0
        let maxX = max(minX, width - cornerRadius - arrowHalfWidth - 4.0)
        return max(minX, min(maxX, anchorX))
    }

    static func makeBubblePath(size: NSSize, anchorX: CGFloat, inset: CGFloat = 0.0) -> CGPath {
        let w = size.width
        let h = size.height
        let bodyTop = max(cornerRadius * 2.0, h - arrowHeight) - inset
        let left = inset
        let right = w - inset
        let bottom = inset
        let r = max(4.0, cornerRadius - inset)
        let ax = clampedAnchorX(anchorX, width: w)
        let hw = arrowHalfWidth
        let tipY = h - inset

        let p = CGMutablePath()
        // Bottom-left -> Bottom-right
        p.move(to: CGPoint(x: left + r, y: bottom))
        p.addLine(to: CGPoint(x: right - r, y: bottom))
        p.addArc(tangent1End: CGPoint(x: right, y: bottom), tangent2End: CGPoint(x: right, y: bottom + r), radius: r)

        // Right edge -> Top-right corner
        p.addLine(to: CGPoint(x: right, y: bodyTop - r))
        p.addArc(tangent1End: CGPoint(x: right, y: bodyTop), tangent2End: CGPoint(x: right - r, y: bodyTop), radius: r)

        // Top edge right of caret -> Smooth S-curved top caret
        p.addLine(to: CGPoint(x: ax + hw, y: bodyTop))
        p.addCurve(
            to: CGPoint(x: ax + 2.3, y: tipY - 1.3),
            control1: CGPoint(x: ax + hw * 0.56, y: bodyTop),
            control2: CGPoint(x: ax + 5.2, y: tipY - 3.8)
        )
        p.addCurve(
            to: CGPoint(x: ax - 2.3, y: tipY - 1.3),
            control1: CGPoint(x: ax + 0.85, y: tipY + 0.35),
            control2: CGPoint(x: ax - 0.85, y: tipY + 0.35)
        )
        p.addCurve(
            to: CGPoint(x: ax - hw, y: bodyTop),
            control1: CGPoint(x: ax - 5.2, y: tipY - 3.8),
            control2: CGPoint(x: ax - hw * 0.56, y: bodyTop)
        )

        // Top edge left of caret -> Top-left corner -> Left edge -> Bottom-left corner
        p.addLine(to: CGPoint(x: left + r, y: bodyTop))
        p.addArc(tangent1End: CGPoint(x: left, y: bodyTop), tangent2End: CGPoint(x: left, y: bodyTop - r), radius: r)
        p.addLine(to: CGPoint(x: left, y: bottom + r))
        p.addArc(tangent1End: CGPoint(x: left, y: bottom), tangent2End: CGPoint(x: left + r, y: bottom), radius: r)
        p.closeSubpath()
        return p
    }

    static func makeMaskImage(size: NSSize, anchorX: CGFloat) -> NSImage {
        let img = NSImage(size: size, flipped: false) { rect in
            guard let ctx = NSGraphicsContext.current?.cgContext else { return false }
            ctx.clear(rect)
            ctx.addPath(makeBubblePath(size: rect.size, anchorX: anchorX, inset: 0.0))
            ctx.setFillColor(NSColor.black.cgColor)
            ctx.fillPath()
            return true
        }
        return img
    }
}

/// Single-window key-capable borderless floating NSPanel hosting Chromium's `RenderWidgetHostViewCocoa`
/// inside macOS 27 Tahoe's curved-caret popover bubble (`22 pt` corners + `11 pt` top caret).
private final class ExtensionPopupPanel: NSPanel {
    var onCancelRequested: (() -> Void)?
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { false }

    override func cancelOperation(_ sender: Any?) {
        onCancelRequested?()
    }
}

/// Translucent curved-caret Liquid Glass backdrop drawn behind Chromium so extensions without
/// an opaque CSS background inherit native macOS 27 behind-window frosted glass (matching Safari).
private final class ExtensionBubbleFillView: NSView {
    var isDark: Bool = false { didSet { updatePathAndColors() } }
    var anchorX: CGFloat = 190.0 { didSet { updatePathAndColors() } }

    private let visualEffectView = NSVisualEffectView()
    private let maskLayer = CAShapeLayer()
    private let tintLayer = CAShapeLayer()

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.masksToBounds = false
        layer?.backgroundColor = NSColor.clear.cgColor
        layer?.mask = maskLayer

        visualEffectView.frame = bounds
        visualEffectView.autoresizingMask = [.width, .height]
        visualEffectView.material = .popover
        visualEffectView.blendingMode = .behindWindow
        visualEffectView.state = .active
        visualEffectView.wantsLayer = true
        addSubview(visualEffectView)

        layer?.addSublayer(tintLayer)
        updatePathAndColors()
    }

    required init?(coder: NSCoder) { fatalError() }

    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    override func layout() {
        super.layout()
        updatePathAndColors()
    }

    func updatePathAndColors() {
        guard bounds.width > 2, bounds.height > 2 else { return }
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        let path = ExtensionBubbleGeometry.makeBubblePath(size: bounds.size, anchorX: anchorX, inset: 0.0)
        maskLayer.frame = bounds
        maskLayer.path = path

        visualEffectView.frame = bounds
        visualEffectView.appearance = NSAppearance(named: isDark ? .darkAqua : .aqua)
        visualEffectView.maskImage = ExtensionBubbleGeometry.makeMaskImage(size: bounds.size, anchorX: anchorX)

        tintLayer.frame = bounds
        tintLayer.path = path
        tintLayer.fillColor = (isDark
            ? NSColor(srgbRed: 0.13, green: 0.13, blue: 0.15, alpha: 0.80)
            : NSColor(srgbRed: 0.99, green: 0.99, blue: 1.0, alpha: 0.80)).cgColor
        CATransaction.commit()
    }
}

/// Non-interactive continuous 0.5pt hairline rim tracing both the 22pt rounded body and curved top caret.
private final class ExtensionBubbleRimView: NSView {
    var isDark: Bool = false { didSet { updateStyle() } }
    var anchorX: CGFloat = 190.0 { didSet { updateStyle() } }

    private let strokeLayer = CAShapeLayer()
    private let highlightLayer = CAShapeLayer()

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.masksToBounds = false
        layer?.backgroundColor = NSColor.clear.cgColor
        strokeLayer.fillColor = nil
        strokeLayer.lineWidth = 0.65
        highlightLayer.fillColor = nil
        highlightLayer.lineWidth = 0.65
        layer?.addSublayer(highlightLayer)
        layer?.addSublayer(strokeLayer)
        updateStyle()
    }

    required init?(coder: NSCoder) { fatalError() }

    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    override func layout() {
        super.layout()
        updateStyle()
    }

    func updateStyle() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        strokeLayer.frame = bounds
        strokeLayer.path = ExtensionBubbleGeometry.makeBubblePath(size: bounds.size, anchorX: anchorX, inset: 0.35)
        strokeLayer.strokeColor = (isDark
            ? NSColor.white.withAlphaComponent(0.20)
            : NSColor.black.withAlphaComponent(0.14)).cgColor

        highlightLayer.frame = bounds
        highlightLayer.path = ExtensionBubbleGeometry.makeBubblePath(size: bounds.size, anchorX: anchorX, inset: 1.0)
        highlightLayer.strokeColor = (isDark
            ? NSColor.white.withAlphaComponent(0.06)
            : NSColor.white.withAlphaComponent(0.55)).cgColor
        CATransaction.commit()
    }
}

final class ExtensionPopoverController: NSObject, NSPopoverDelegate {
    var persistPopupSizes = true
    var onCloseExtensionPopup: ((String) -> Void)?
    var onLoadUnpackedRequested: (() -> Void)?
    var onInstallCRXRequested: (() -> Void)?
    var onOpenChromeWebStore: (() -> Void)?
    var onRemoveExtension: ((String) -> Void)?
    var onToggleToolbarPin: ((String, Bool) -> Void)?

    private static let popupPreferredSizeNotification = Notification.Name("SXExtensionPopupPreferredSizeDidChangeNotification")
    private static let popupShouldCloseNotification = Notification.Name("SXExtensionPopupShouldCloseNotification")
    private static let bubbleCornerRadius: CGFloat = ExtensionBubbleGeometry.cornerRadius
    private static let arrowHeight: CGFloat = ExtensionBubbleGeometry.arrowHeight
    /// Transparent pad around the bubble inside the borderless NSPanel so spring overshoot never clips at panel edges.
    private static let springBleedPad: CGFloat = 18.0
    private static let openDuration: CFTimeInterval = 0.240
    private static let revealStartDelay: CFTimeInterval = 0.115
    private static let revealCrossfadeDuration: CFTimeInterval = 0.080
    private static let preloadMaxWaitDuration: CFTimeInterval = 0.340
    private static let closeDuration: CFTimeInterval = 0.155

    // Pure AppKit NSPopover (Manage Extensions / non-HTML fallback)
    private var activePopover: NSPopover?
    private var isManagePopover: Bool = false

    // Single-window NSPanel for live Chromium `chrome-extension://` popups
    private var activePanel: ExtensionPopupPanel?
    private weak var activeParentWindow: NSWindow?
    private weak var activeAnchorView: NSView?
    private weak var activeStageView: NSView?
    private weak var activeBloomShellView: NSView?
    private weak var activeBloomGlassView: NSVisualEffectView?
    private weak var activeBloomMaskLayer: CAShapeLayer?
    private weak var activeBloomTintLayer: CAShapeLayer?
    private weak var activeBloomRimView: ExtensionBubbleRimView?
    private weak var activeFillView: ExtensionBubbleFillView?
    private weak var activePopupContainer: NSView?
    private weak var activeRimView: ExtensionBubbleRimView?
    private var activeExtensionID: String?
    private var activeContentSize: NSSize = NSSize(width: 380, height: 520)
    private var activeAnchorXInPanel: CGFloat = 190.0
    private var activeIsDark: Bool = false

    private var isPreloadingBeforeBloom: Bool = false
    private var isOpeningBloomActive: Bool = false
    private var hasStartedVisibleBloom: Bool = false
    private var pendingPreloadSafetyWork: DispatchWorkItem?
    private var pendingRevealWork: DispatchWorkItem?
    private var pendingShadowWork: DispatchWorkItem?
    private var pendingFinishWork: DispatchWorkItem?
    private var pendingCloseTeardownWork: DispatchWorkItem?
    private var pendingCloseTeardown: (() -> Void)?
    private var deferredResizeSize: NSSize?

    static func cachedPopupSize(for extensionID: String) -> NSSize {
        ExtensionPopupSizes.cachedPopupSize(for: extensionID)
    }

    static func savePopupSize(_ size: NSSize, for extensionID: String) {
        ExtensionPopupSizes.savePopupSize(size, for: extensionID)
    }

    private var popupSizeObserver: NSObjectProtocol?
    private var popupCloseObserver: NSObjectProtocol?
    private var localDismissMonitor: Any?
    private var globalDismissMonitor: Any?
    private var appResignObserver: NSObjectProtocol?
    private var panelResignKeyObserver: NSObjectProtocol?
    private var parentResignMainObserver: NSObjectProtocol?
    private var parentMiniaturizeObserver: NSObjectProtocol?
    private var parentWillCloseObserver: NSObjectProtocol?

    deinit {
        removeDismissMonitors()
        if let popupSizeObserver {
            NotificationCenter.default.removeObserver(popupSizeObserver)
        }
        if let popupCloseObserver {
            NotificationCenter.default.removeObserver(popupCloseObserver)
        }
    }

    private func removeDismissMonitors() {
        if let localDismissMonitor {
            NSEvent.removeMonitor(localDismissMonitor)
            self.localDismissMonitor = nil
        }
        if let globalDismissMonitor {
            NSEvent.removeMonitor(globalDismissMonitor)
            self.globalDismissMonitor = nil
        }
        if let appResignObserver {
            NotificationCenter.default.removeObserver(appResignObserver)
            self.appResignObserver = nil
        }
        if let panelResignKeyObserver {
            NotificationCenter.default.removeObserver(panelResignKeyObserver)
            self.panelResignKeyObserver = nil
        }
        if let parentResignMainObserver {
            NotificationCenter.default.removeObserver(parentResignMainObserver)
            self.parentResignMainObserver = nil
        }
        if let parentMiniaturizeObserver {
            NotificationCenter.default.removeObserver(parentMiniaturizeObserver)
            self.parentMiniaturizeObserver = nil
        }
        if let parentWillCloseObserver {
            NotificationCenter.default.removeObserver(parentWillCloseObserver)
            self.parentWillCloseObserver = nil
        }
    }

    private func cancelPendingBloomTimers() {
        pendingPreloadSafetyWork?.cancel()
        pendingPreloadSafetyWork = nil
        pendingRevealWork?.cancel()
        pendingRevealWork = nil
        pendingShadowWork?.cancel()
        pendingShadowWork = nil
        pendingFinishWork?.cancel()
        pendingFinishWork = nil
        isPreloadingBeforeBloom = false
        isOpeningBloomActive = false
        hasStartedVisibleBloom = false
        deferredResizeSize = nil
    }

    private func installDismissMonitors() {
        removeDismissMonitors()
        localDismissMonitor = NSEvent.addLocalMonitorForEvents(matching: [.leftMouseDown, .rightMouseDown, .otherMouseDown, .keyDown]) { [weak self] event in
            guard let self, let panel = self.activePanel, panel.isVisible else { return event }
            if panel.attachedSheet != nil || event.window?.sheetParent === panel { return event }
            if event.type == .keyDown {
                if event.keyCode == 53 { // Escape
                    self.closeActivePopover(animated: true)
                    return nil
                }
                let mods = event.modifierFlags.intersection([.command, .shift, .option, .control])
                if mods.contains(.command) {
                    let ch = (event.charactersIgnoringModifiers ?? "").lowercased()
                    let isTabNumber = (mods == .command) && ((Int(ch).map { (1...9).contains($0) } ?? false) || [18, 19, 20, 21, 23, 22, 26, 28, 25].contains(event.keyCode))
                    let isWindowOpeningShortcut = (mods == .command && (ch == "," || ch == "n" || ch == "q" || ch == "h"))
                        || (mods == [.command, .shift] && ch == "n")
                    let isBrowserCommand = isTabNumber || isWindowOpeningShortcut
                        || (mods == .command && ["l", "t", "w", "s", "o", "f", "r"].contains(ch))
                        || (mods == [.command, .shift] && ["t", "w", "[" , "]"].contains(ch))
                        || (mods == [.command, .option] && (event.keyCode == 123 || event.keyCode == 124 || ch == "f"))
                    if isBrowserCommand {
                        self.closeActivePopover(animated: false, restoreParentKey: !isWindowOpeningShortcut)
                    }
                }
                return event
            }
            if event.window === panel {
                return event
            }
            if let anchor = self.activeAnchorView,
               let anchorWin = anchor.window,
               event.window === anchorWin {
                let pt = anchor.convert(event.locationInWindow, from: nil)
                if anchor.bounds.contains(pt) {
                    if event.type == .leftMouseDown {
                        self.closeActivePopover(animated: true)
                        return nil
                    }
                    return event
                }
            }
            self.closeActivePopover(animated: true, restoreParentKey: false)
            return event
        }
        globalDismissMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseDown, .rightMouseDown]) { [weak self] _ in
            DispatchQueue.main.async {
                self?.closeActivePopover(animated: true, restoreParentKey: false)
            }
        }
        appResignObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didResignActiveNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.closeActivePopover(animated: false, restoreParentKey: false)
        }
        if let panel = activePanel {
            panelResignKeyObserver = NotificationCenter.default.addObserver(
                forName: NSWindow.didResignKeyNotification,
                object: panel,
                queue: .main
            ) { [weak self, weak panel] _ in
                DispatchQueue.main.async { [weak self, weak panel] in
                    guard let self,
                          let panel,
                          self.activePanel === panel,
                          !self.isPreloadingBeforeBloom,
                          !self.isOpeningBloomActive,
                          panel.attachedSheet == nil, !panel.isKeyWindow else { return }
                    self.closeActivePopover(animated: false, restoreParentKey: false)
                }
            }
        }
        if let parentWin = activeParentWindow {
            parentResignMainObserver = NotificationCenter.default.addObserver(
                forName: NSWindow.didResignMainNotification,
                object: parentWin,
                queue: .main
            ) { [weak self] _ in
                self?.closeActivePopover(animated: false, restoreParentKey: false)
            }
            parentMiniaturizeObserver = NotificationCenter.default.addObserver(
                forName: NSWindow.didMiniaturizeNotification,
                object: parentWin,
                queue: .main
            ) { [weak self] _ in
                self?.closeActivePopover(animated: false, restoreParentKey: false)
            }
            parentWillCloseObserver = NotificationCenter.default.addObserver(
                forName: NSWindow.willCloseNotification,
                object: parentWin,
                queue: .main
            ) { [weak self] _ in
                self?.closeActivePopover(animated: false, restoreParentKey: false)
            }
        }
    }

    private func findRenderWidgetHostView(in root: NSView?) -> NSView? {
        guard let root else { return nil }
        for sub in root.subviews {
            if NSStringFromClass(type(of: sub)).contains("RenderWidgetHostView") {
                return sub
            }
            if let nested = findRenderWidgetHostView(in: sub) {
                return nested
            }
        }
        return nil
    }

    private func focusChromiumInsidePanel(_ panel: ExtensionPopupPanel) {
        guard panel.isKeyWindow, panel.attachedSheet == nil, NSApp.isActive else { return }
        if let rwhv = findRenderWidgetHostView(in: activePopupContainer) {
            panel.makeFirstResponder(rwhv)
        }
    }

    /// Positions the curved-caret bubble directly below the clicked toolbar icon (`2 pt` gap from capsule bottom to caret tip),
    /// horizontally centered on the icon and clamped cleanly to visible screen bounds (matching macOS 27 Safari `open_1to1.png`).
    private func computePanelLayout(
        contentSize: NSSize,
        anchorView: NSView,
        parentWindow: NSWindow
    ) -> (frame: NSRect, bubbleOriginInPanel: NSPoint, bubbleSize: NSSize, anchorXInBubble: CGFloat) {
        let w = round(contentSize.width)
        let totalH = round(contentSize.height + Self.arrowHeight)
        let pad = Self.springBleedPad
        let anchorInWin = anchorView.convert(anchorView.bounds, to: nil)
        let anchorOnScreen = parentWindow.convertToScreen(anchorInWin)
        let screenFrame = (parentWindow.screen ?? NSScreen.main)?.visibleFrame
            ?? NSRect(x: 0, y: 0, width: 1440, height: 900)

        let gapBelowToolbar: CGFloat = 2.0
        let screenMargin: CGFloat = 8.0

        let rawX = round(anchorOnScreen.midX - w * 0.5)
        let bx = max(screenFrame.minX + screenMargin, min(screenFrame.maxX - w - screenMargin, rawX))
        let by = max(screenFrame.minY + screenMargin, round(anchorOnScreen.minY - gapBelowToolbar - totalH))

        let anchorX = ExtensionBubbleGeometry.clampedAnchorX(anchorOnScreen.midX - bx, width: w)
        // Expand borderless panel by `pad` on left, right, and bottom so CASpringAnimation overshoot never clips!
        let panelFrame = NSRect(x: bx - pad, y: by - pad, width: w + pad * 2.0, height: totalH + pad)
        return (panelFrame, NSPoint(x: pad, y: pad), NSSize(width: w, height: totalH), anchorX)
    }

    private func flushPendingAnimatedCloseIfNeeded() {
        pendingCloseTeardownWork?.cancel()
        pendingCloseTeardownWork = nil
        if let teardown = pendingCloseTeardown {
            pendingCloseTeardown = nil
            teardown()
        }
    }

    private func closeActivePopover(animated: Bool, restoreParentKey: Bool = true) {
        flushPendingAnimatedCloseIfNeeded()
        cancelPendingBloomTimers()
        removeDismissMonitors()

        (activeAnchorView as? ExtensionToolbarIconButton)?.setPopupActive(false)

        let oldPop = activePopover
        let oldPanel = activePanel
        let oldParentWin = activeParentWindow
        let oldExtID = activeExtensionID
        let oldWasManage = isManagePopover
        let oldFill = activeFillView
        let oldContent = activePopupContainer
        let oldRim = activeRimView
        let oldStage = activeStageView
        let oldBloomShell = activeBloomShellView
        let oldAnchorX = activeAnchorXInPanel
        let oldIsDark = activeIsDark

        oldPop?.delegate = nil
        activePopover = nil
        activePanel = nil
        activeParentWindow = nil
        activeAnchorView = nil
        activeStageView = nil
        activeBloomShellView = nil
        activeBloomGlassView = nil
        activeBloomMaskLayer = nil
        activeBloomTintLayer = nil
        activeBloomRimView = nil
        activeFillView = nil
        activePopupContainer = nil
        activeRimView = nil
        activeExtensionID = nil
        isManagePopover = false

        var didTeardown = false
        let teardown = { [weak self] in
            guard !didTeardown else { return }
            didTeardown = true
            if let oldExtID, !oldWasManage {
                self?.onCloseExtensionPopup?(oldExtID)
            }
            if let oldPanel {
                oldParentWin?.removeChildWindow(oldPanel)
                oldPanel.orderOut(nil)
            }
            if restoreParentKey,
               let oldParentWin,
               oldParentWin.isVisible,
               self?.activePanel == nil,
               NSApp.isActive,
               (NSApp.keyWindow == nil || NSApp.keyWindow === oldPanel || NSApp.keyWindow === oldParentWin) {
                oldParentWin.makeKey()
            }
        }

        if let oldPanel {
            if animated && oldPanel.isVisible && oldPanel.alphaValue > 0.05, let stage = oldStage ?? oldPanel.contentView {
                let fullBounds = stage.bounds
                let appearance = NSAppearance(named: oldIsDark ? .darkAqua : .aqua)

                // Build or reuse a pure-AppKit curved-caret frosted glass shell for tear-free reverse bloom
                let closeShell: NSView
                if let existingBloom = oldBloomShell, existingBloom.superview === stage {
                    closeShell = existingBloom
                } else {
                    let cs = NSView(frame: fullBounds)
                    cs.wantsLayer = true
                    cs.layer?.masksToBounds = false
                    cs.layer?.backgroundColor = NSColor.clear.cgColor
                    cs.layer?.zPosition = 20

                    let maskPath = ExtensionBubbleGeometry.makeBubblePath(size: fullBounds.size, anchorX: oldAnchorX, inset: 0.0)
                    let maskLayer = CAShapeLayer()
                    maskLayer.frame = fullBounds
                    maskLayer.path = maskPath
                    cs.layer?.mask = maskLayer

                    let glass = NSVisualEffectView(frame: fullBounds)
                    glass.material = .popover
                    glass.blendingMode = .behindWindow
                    glass.state = .active
                    glass.appearance = appearance
                    glass.wantsLayer = true
                    glass.maskImage = ExtensionBubbleGeometry.makeMaskImage(size: fullBounds.size, anchorX: oldAnchorX)
                    cs.addSubview(glass)

                    let tint = CAShapeLayer()
                    tint.frame = fullBounds
                    tint.path = maskPath
                    tint.fillColor = (oldIsDark
                        ? NSColor(srgbRed: 0.16, green: 0.16, blue: 0.18, alpha: 0.72)
                        : NSColor(srgbRed: 0.98, green: 0.98, blue: 0.99, alpha: 0.76)).cgColor
                    cs.layer?.addSublayer(tint)

                    let rim = ExtensionBubbleRimView(frame: fullBounds)
                    rim.isDark = oldIsDark
                    rim.anchorX = oldAnchorX
                    cs.addSubview(rim)

                    cs.alphaValue = 0.0
                    stage.addSubview(cs)
                    closeShell = cs
                }

                // 1. Melt live extension UI smoothly into the pure-glass shell (0..42ms), then hide Chromium
                NSAnimationContext.runAnimationGroup { ctx in
                    ctx.duration = 0.042
                    ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                    closeShell.animator().alphaValue = 1.0
                    oldContent?.animator().alphaValue = 0.0
                    oldFill?.animator().alphaValue = 0.0
                    oldRim?.animator().alphaValue = 0.0
                }
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.042) {
                    oldPanel.hasShadow = false
                    oldContent?.isHidden = true
                }

                // 2. Smooth 120Hz reverse-bloom shrinking back up into the clicked extension icon caret apex
                if let layer = closeShell.layer {
                    let ax = oldAnchorX
                    let apexY = fullBounds.height
                    var endT = CATransform3DIdentity
                    endT = CATransform3DTranslate(endT, ax, apexY, 0)
                    endT = CATransform3DScale(endT, 0.46, 0.30, 1.0)
                    endT = CATransform3DTranslate(endT, -ax, -apexY, 0)

                    let shrink = CABasicAnimation(keyPath: "transform")
                    shrink.preferFullRefreshRate()
                    shrink.fromValue = NSValue(caTransform3D: layer.presentation()?.transform ?? CATransform3DIdentity)
                    shrink.toValue = NSValue(caTransform3D: endT)
                    shrink.duration = Self.closeDuration
                    shrink.timingFunction = CAMediaTimingFunction(controlPoints: 0.32, 0.0, 0.78, 1.0)
                    shrink.fillMode = .forwards
                    shrink.isRemovedOnCompletion = false
                    layer.add(shrink, forKey: "sxCloseShrink")

                    let fadeOut = CABasicAnimation(keyPath: "opacity")
                    fadeOut.preferFullRefreshRate()
                    fadeOut.fromValue = 1.0
                    fadeOut.toValue = 0.0
                    fadeOut.beginTime = CACurrentMediaTime() + 0.042
                    fadeOut.duration = Self.closeDuration - 0.042
                    fadeOut.timingFunction = CAMediaTimingFunction(name: .easeIn)
                    fadeOut.fillMode = .forwards
                    fadeOut.isRemovedOnCompletion = false
                    layer.add(fadeOut, forKey: "sxCloseFade")
                }

                pendingCloseTeardown = teardown
                let work = DispatchWorkItem { [weak self] in
                    self?.pendingCloseTeardownWork = nil
                    self?.pendingCloseTeardown = nil
                    teardown()
                }
                pendingCloseTeardownWork = work
                DispatchQueue.main.asyncAfter(deadline: .now() + Self.closeDuration + 0.015, execute: work)
            } else {
                teardown()
            }
        } else {
            teardown()
        }
        if let oldPop {
            oldPop.close()
        }
    }

    private func closeActivePopoverImmediately() {
        closeActivePopover(animated: false)
    }

    var isShown: Bool {
        activePanel != nil || activePopover?.isShown == true
    }

    func close(restoreParentKey: Bool = true) {
        closeActivePopover(animated: false, restoreParentKey: restoreParentKey)
    }

    private func applyPanelResize(_ target: NSSize) {
        if persistPopupSizes, let extID = activeExtensionID {
            Self.savePopupSize(target, for: extID)
        }
        guard let panel = activePanel, panel.isVisible else { return }
        if abs(activeContentSize.width - target.width) <= 3.0 &&
           abs(activeContentSize.height - target.height) <= 3.0 {
            return
        }
        activeContentSize = target

        let pad = Self.springBleedPad
        let nextFrame: NSRect
        let bubbleSize = NSSize(width: target.width, height: round(target.height + Self.arrowHeight))
        let nextAnchorX: CGFloat
        if let anchor = activeAnchorView, let parentWin = activeParentWindow {
            let layout = computePanelLayout(contentSize: target, anchorView: anchor, parentWindow: parentWin)
            nextFrame = layout.frame
            nextAnchorX = layout.anchorXInBubble
        } else {
            let topY = panel.frame.maxY
            let panelH = bubbleSize.height + pad
            nextFrame = NSRect(x: panel.frame.minX, y: round(topY - panelH), width: bubbleSize.width + pad * 2.0, height: panelH)
            nextAnchorX = ExtensionBubbleGeometry.clampedAnchorX(activeAnchorXInPanel, width: target.width)
        }
        activeAnchorXInPanel = nextAnchorX

        let stageFrame = NSRect(origin: NSPoint(x: pad, y: pad), size: bubbleSize)
        let fullBounds = NSRect(origin: .zero, size: bubbleSize)
        let bodyBounds = NSRect(x: 0, y: 0, width: target.width, height: target.height)

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        panel.setFrame(nextFrame, display: true, animate: false)
        activeStageView?.frame = stageFrame
        activeBloomShellView?.frame = fullBounds
        let bubblePath = ExtensionBubbleGeometry.makeBubblePath(size: fullBounds.size, anchorX: nextAnchorX, inset: 0.0)
        if let mask = activeBloomMaskLayer {
            mask.frame = fullBounds
            mask.path = bubblePath
        }
        if let tint = activeBloomTintLayer {
            tint.frame = fullBounds
            tint.path = bubblePath
        }
        if let bloom = activeBloomGlassView {
            bloom.frame = fullBounds
            bloom.maskImage = ExtensionBubbleGeometry.makeMaskImage(size: fullBounds.size, anchorX: nextAnchorX)
        }
        if let bloomRim = activeBloomRimView {
            bloomRim.frame = fullBounds
            bloomRim.anchorX = nextAnchorX
            bloomRim.updateStyle()
        }
        if let fill = activeFillView {
            fill.frame = fullBounds
            fill.anchorX = nextAnchorX
            fill.updatePathAndColors()
        }
        if let container = activePopupContainer {
            container.frame = bodyBounds
            for sub in container.subviews {
                if !NSEqualRects(sub.frame, bodyBounds) {
                    sub.frame = bodyBounds
                }
            }
        }
        if let rim = activeRimView {
            rim.frame = fullBounds
            rim.anchorX = nextAnchorX
            rim.updateStyle()
        }
        CATransaction.commit()
        panel.invalidateShadow()
    }

    /// Launches the visible spring-bouncy pure-glass bloom ONLY after the inner Chromium extension page
    /// has already mounted its DOM (or hit the short preload safety cap), so the bloom crossfades
    /// directly into the ready UI with crisp macOS 27 spring overshoot, zero stall, and zero size jump!
    private func startVisibleBloomAnimation() {
        guard !hasStartedVisibleBloom,
              let panel = activePanel,
              let stage = activeStageView,
              let bloomShell = activeBloomShellView,
              let contentClip = activePopupContainer else {
            return
        }
        hasStartedVisibleBloom = true
        isPreloadingBeforeBloom = false
        isOpeningBloomActive = true
        pendingPreloadSafetyWork?.cancel()
        pendingPreloadSafetyWork = nil

        // Apply exact measured preferred size silently BEFORE making the panel visible!
        if let pendingSize = deferredResizeSize {
            deferredResizeSize = nil
            applyPanelResize(pendingSize)
        }

        let fullBounds = stage.bounds
        let ax = activeAnchorXInPanel

        // Keep Chromium cleanly hidden behind bloomShell for the first 115ms of the spring bloom
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        contentClip.isHidden = true
        contentClip.alphaValue = 0.0
        activeFillView?.alphaValue = 0.0
        activeRimView?.alphaValue = 0.0
        bloomShell.alphaValue = 1.0
        CATransaction.commit()

        // Tactile macOS 27 Tahoe spring bounce from the curved caret apex (anchorX, totalH):
        // Overshoots smoothly ~4% past 1.0x into the transparent bleed margin and settles cleanly to 1.0x!
        if let stageLayer = stage.layer {
            let apexY = fullBounds.height
            var startT = CATransform3DIdentity
            startT = CATransform3DTranslate(startT, ax, apexY, 0)
            startT = CATransform3DScale(startT, 0.44, 0.28, 1.0)
            startT = CATransform3DTranslate(startT, -ax, -apexY, 0)

            let spring = CASpringAnimation(keyPath: "transform")
            spring.preferFullRefreshRate()
            spring.fromValue = NSValue(caTransform3D: startT)
            spring.toValue = NSValue(caTransform3D: CATransform3DIdentity)
            spring.mass = 1.0
            spring.stiffness = 400.0
            spring.damping = 27.5
            spring.initialVelocity = 2.0
            spring.duration = spring.settlingDuration
            spring.isRemovedOnCompletion = true
            stageLayer.add(spring, forKey: "sxBloomSpring")

            let fadeAnim = CABasicAnimation(keyPath: "opacity")
            fadeAnim.preferFullRefreshRate()
            fadeAnim.fromValue = 0.0
            fadeAnim.toValue = 1.0
            fadeAnim.duration = 0.045
            fadeAnim.timingFunction = CAMediaTimingFunction(name: .easeOut)
            fadeAnim.isRemovedOnCompletion = true
            stageLayer.add(fadeAnim, forKey: "sxBloomOpacity")
        }

        panel.alphaValue = 1.0
        panel.makeKeyAndOrderFront(nil)

        // t = 115ms (right as the spring reaches peak bounce): reveal ALREADY-LOADED Chromium underneath bloomShell
        // and crossfade bloomShell out smoothly over 80ms as the bubble finishes its gentle spring settle!
        let revealWork = DispatchWorkItem { [weak self, weak panel, weak bloomShell, weak contentClip] in
            guard let self, let panel, self.activePanel === panel, let bloomShell, let contentClip else { return }
            self.isOpeningBloomActive = false

            if let pendingSize = self.deferredResizeSize {
                self.deferredResizeSize = nil
                self.applyPanelResize(pendingSize)
            }

            CATransaction.begin()
            CATransaction.setDisableActions(true)
            contentClip.frame = NSRect(origin: .zero, size: self.activeContentSize)
            contentClip.isHidden = false
            contentClip.alphaValue = 1.0
            self.activeFillView?.alphaValue = 1.0
            self.activeRimView?.alphaValue = 1.0
            CATransaction.commit()

            panel.hasShadow = true
            panel.invalidateShadow()

            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = Self.revealCrossfadeDuration
                ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                bloomShell.animator().alphaValue = 0.0
            }
        }
        pendingRevealWork = revealWork
        DispatchQueue.main.asyncAfter(deadline: .now() + Self.revealStartDelay, execute: revealWork)

        // t = 210ms: remove temporary bloomShell cleanly and focus Chromium
        let finishWork = DispatchWorkItem { [weak self, weak panel, weak bloomShell] in
            guard let self, let panel, self.activePanel === panel else { return }
            bloomShell?.removeFromSuperview()
            self.activeBloomShellView = nil
            self.activeBloomGlassView = nil
            self.activeBloomMaskLayer = nil
            self.activeBloomTintLayer = nil
            self.activeBloomRimView = nil
            panel.hasShadow = true
            panel.invalidateShadow()
            self.focusChromiumInsidePanel(panel)
        }
        pendingFinishWork = finishWork
        DispatchQueue.main.asyncAfter(deadline: .now() + Self.revealStartDelay + Self.revealCrossfadeDuration + 0.02, execute: finishWork)
    }

    private func installPopupSizeObserverIfNeeded() {
        if popupCloseObserver == nil {
            popupCloseObserver = NotificationCenter.default.addObserver(
                forName: Self.popupShouldCloseNotification,
                object: nil,
                queue: .main
            ) { [weak self] note in
                guard let self,
                      !self.isManagePopover,
                      let panel = self.activePanel, panel.isVisible else { return }
                if let extID = note.userInfo?["extensionID"] as? String,
                   !extID.isEmpty,
                   let activeID = self.activeExtensionID,
                   extID.lowercased() != activeID.lowercased() {
                    return
                }
                self.closeActivePopover(animated: true)
            }
        }
        guard popupSizeObserver == nil else { return }
        popupSizeObserver = NotificationCenter.default.addObserver(
            forName: Self.popupPreferredSizeNotification,
            object: nil,
            queue: .main
        ) { [weak self] note in
            guard let self,
                  !self.isManagePopover,
                  let panel = self.activePanel, panel.isVisible,
                  let info = note.userInfo else { return }
            if let extID = info["extensionID"] as? String,
               let activeID = self.activeExtensionID,
               extID.lowercased() != activeID.lowercased() {
                return
            }
            guard let w = (info["width"] as? NSNumber)?.doubleValue,
                  let h = (info["height"] as? NSNumber)?.doubleValue,
                  w >= 80, h >= 60 else { return }
            let target = NSSize(
                width: round(max(240.0, min(600.0, CGFloat(w)))),
                height: round(max(120.0, min(600.0, CGFloat(h))))
            )
            let isDomReady = (info["contentReady"] as? Bool) ?? false
            if self.isPreloadingBeforeBloom {
                if self.persistPopupSizes { Self.savePopupSize(target, for: self.activeExtensionID ?? "") }
                self.deferredResizeSize = target
                if isDomReady {
                    // Wait 1 compositor paint frame (~24ms) so Chromium's GPU surface has painted the real DOM, then start the bloom!
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.024) { [weak self, weak panel] in
                        guard let self, let panel, self.activePanel === panel else { return }
                        self.startVisibleBloomAnimation()
                    }
                }
            } else if self.isOpeningBloomActive {
                if self.persistPopupSizes { Self.savePopupSize(target, for: self.activeExtensionID ?? "") }
                self.deferredResizeSize = target
            } else {
                self.applyPanelResize(target)
            }
        }
    }

    func toggleExtensionPopup(
        for item: BrowserExtensionItem,
        relativeTo anchorView: NSView,
        isDark: Bool,
        createPopupView: (_ width: CGFloat, _ height: CGFloat, _ host: NSView) -> NSView?
    ) {
        let alreadyOpenSame =
            !isManagePopover &&
            activeExtensionID == item.id &&
            (activePanel?.isVisible == true || activePopover?.isShown == true)
        if alreadyOpenSame {
            closeActivePopover(animated: true)
            return
        }
        closeActivePopoverImmediately()
        installPopupSizeObserverIfNeeded()

        let hasHTMLPopup = (item.popupURL != nil)
        if hasHTMLPopup, let parentWin = anchorView.window {
            let initialContentSize = persistPopupSizes ? Self.cachedPopupSize(for: item.id) : NSSize(width: 380, height: 520)
            let appearance = NSAppearance(named: isDark ? .darkAqua : .aqua)
            let layout = computePanelLayout(contentSize: initialContentSize, anchorView: anchorView, parentWindow: parentWin)
            let panelBounds = NSRect(origin: .zero, size: layout.frame.size)
            let stageFrame = NSRect(origin: layout.bubbleOriginInPanel, size: layout.bubbleSize)
            let fullBounds = NSRect(origin: .zero, size: layout.bubbleSize)
            let bodyBounds = NSRect(x: 0, y: 0, width: initialContentSize.width, height: initialContentSize.height)

            let panel = ExtensionPopupPanel(
                contentRect: layout.frame,
                styleMask: [.borderless],
                backing: .buffered,
                defer: false
            )
            panel.isOpaque = false
            panel.backgroundColor = .clear
            panel.hasShadow = false
            panel.level = .floating
            panel.collectionBehavior = [.transient, .ignoresCycle, .fullScreenAuxiliary]
            panel.isExcludedFromWindowsMenu = true
            panel.isReleasedWhenClosed = false
            panel.isMovable = false
            panel.isMovableByWindowBackground = false
            panel.acceptsMouseMovedEvents = true
            panel.hidesOnDeactivate = false
            panel.appearance = appearance
            panel.onCancelRequested = { [weak self] in
                self?.closeActivePopover(animated: true)
            }

            // Transparent root with 18pt spring bleed margin so CASpringAnimation overshoot never clips!
            let root = NSView(frame: panelBounds)
            root.wantsLayer = true
            root.layer?.masksToBounds = false
            root.layer?.backgroundColor = NSColor.clear.cgColor

            let stage = NSView(frame: stageFrame)
            stage.wantsLayer = true
            stage.layer?.masksToBounds = false
            stage.layer?.backgroundColor = NSColor.clear.cgColor
            root.addSubview(stage)

            // 1. Settled opaque caret+body surface (revealed underneath bloomShell right when bloom lands).
            let fillView = ExtensionBubbleFillView(frame: fullBounds)
            fillView.isDark = isDark
            fillView.anchorX = layout.anchorXInBubble
            fillView.alphaValue = 0.0
            fillView.autoresizingMask = [.width, .height]
            stage.addSubview(fillView)

            // 2. Chromium popup container: transparent layer so extensions without an opaque CSS background
            //    composite directly over `ExtensionBubbleFillView`'s behind-window frosted glass.
            let contentClip = NSView(frame: bodyBounds)
            contentClip.wantsLayer = true
            contentClip.layer?.cornerRadius = Self.bubbleCornerRadius
            contentClip.layer?.cornerCurve = .continuous
            contentClip.layer?.masksToBounds = true
            contentClip.layer?.isOpaque = false
            contentClip.layer?.backgroundColor = NSColor.clear.cgColor
            contentClip.alphaValue = 1.0
            stage.addSubview(contentClip)

            // 3. Settled continuous hairline rim tracing both the 22pt corners and curved top caret.
            let rimView = ExtensionBubbleRimView(frame: fullBounds)
            rimView.isDark = isDark
            rimView.anchorX = layout.anchorXInBubble
            rimView.alphaValue = 0.0
            rimView.autoresizingMask = [.width, .height]
            stage.addSubview(rimView)

            // 4. Dedicated PURE-APPKIT bloom shell ON TOP of Chromium (zero remote CALayerHost inside!).
            //    Explicit CAShapeLayer mask guarantees crisp 22pt rounded corners + curved caret on EVERY single frame!
            let bloomShell = NSView(frame: fullBounds)
            bloomShell.wantsLayer = true
            bloomShell.layer?.masksToBounds = false
            bloomShell.layer?.backgroundColor = NSColor.clear.cgColor
            bloomShell.layer?.zPosition = 20
            bloomShell.autoresizingMask = [.width, .height]

            let bloomMaskPath = ExtensionBubbleGeometry.makeBubblePath(size: fullBounds.size, anchorX: layout.anchorXInBubble, inset: 0.0)
            let bloomMask = CAShapeLayer()
            bloomMask.frame = fullBounds
            bloomMask.path = bloomMaskPath
            bloomShell.layer?.mask = bloomMask

            let bloomGlass = NSVisualEffectView(frame: fullBounds)
            bloomGlass.material = .popover
            bloomGlass.blendingMode = .behindWindow
            bloomGlass.state = .active
            bloomGlass.appearance = appearance
            bloomGlass.wantsLayer = true
            bloomGlass.maskImage = ExtensionBubbleGeometry.makeMaskImage(size: fullBounds.size, anchorX: layout.anchorXInBubble)
            bloomGlass.autoresizingMask = [.width, .height]
            bloomShell.addSubview(bloomGlass)

            let bloomTintLayer = CAShapeLayer()
            bloomTintLayer.frame = fullBounds
            bloomTintLayer.path = bloomMaskPath
            bloomTintLayer.fillColor = (isDark
                ? NSColor(srgbRed: 0.16, green: 0.16, blue: 0.18, alpha: 0.72)
                : NSColor(srgbRed: 0.98, green: 0.98, blue: 0.99, alpha: 0.76)).cgColor
            bloomShell.layer?.addSublayer(bloomTintLayer)

            let bloomRim = ExtensionBubbleRimView(frame: fullBounds)
            bloomRim.isDark = isDark
            bloomRim.anchorX = layout.anchorXInBubble
            bloomRim.autoresizingMask = [.width, .height]
            bloomShell.addSubview(bloomRim)
            stage.addSubview(bloomShell)

            // Keep panel completely invisible (`alphaValue = 0.0`) while ordered front so Chromium's GPU compositor
            // renders the real extension DOM right before the visible spring bloom animation begins!
            panel.alphaValue = 0.0
            panel.contentView = root
            parentWin.addChildWindow(panel, ordered: .above)
            (anchorView as? ExtensionToolbarIconButton)?.setPopupActive(true)

            activePanel = panel
            activeParentWindow = parentWin
            activeAnchorView = anchorView
            activeStageView = stage
            activeBloomShellView = bloomShell
            activeBloomGlassView = bloomGlass
            activeBloomMaskLayer = bloomMask
            activeBloomTintLayer = bloomTintLayer
            activeBloomRimView = bloomRim
            activeFillView = fillView
            activePopupContainer = contentClip
            activeRimView = rimView
            activeExtensionID = item.id
            activeContentSize = initialContentSize
            activeAnchorXInPanel = layout.anchorXInBubble
            activeIsDark = isDark
            isPreloadingBeforeBloom = true
            isOpeningBloomActive = false
            hasStartedVisibleBloom = false
            deferredResizeSize = nil
            isManagePopover = false
            installDismissMonitors()

            if let popupView = createPopupView(bodyBounds.width, bodyBounds.height, contentClip) {
                popupView.frame = NSRect(origin: .zero, size: bodyBounds.size)
                popupView.autoresizingMask = [.width, .height]
                if popupView.superview !== contentClip {
                    contentClip.addSubview(popupView)
                }

                // Order panel on screen at alpha 0.0 so Blink/Chromium immediately lays out and paints the inner page
                panel.orderFront(nil)

                // Safety cap (340ms): guarantee bloom launches promptly even for static pages without dynamic DOM signals
                let safetyWork = DispatchWorkItem { [weak self, weak panel] in
                    guard let self, let panel, self.activePanel === panel else { return }
                    self.startVisibleBloomAnimation()
                }
                pendingPreloadSafetyWork = safetyWork
                DispatchQueue.main.asyncAfter(deadline: .now() + Self.preloadMaxWaitDuration, execute: safetyWork)
                return
            } else {
                closeActivePopoverImmediately()
            }
        }

        // Pure AppKit fallback when an extension has no HTML popup
        let fallback = buildNoPopupFallbackView(item: item, width: 280, isDark: isDark)
        let container = NSView(frame: fallback.bounds)
        container.wantsLayer = true
        container.addSubview(fallback)

        let pop = NSPopover()
        pop.behavior = .transient
        pop.animates = true
        pop.delegate = self
        pop.appearance = NSAppearance(named: isDark ? .darkAqua : .aqua)
        let vc = NSViewController()
        vc.view = container
        pop.contentViewController = vc
        pop.contentSize = fallback.bounds.size

        activePopover = pop
        activeExtensionID = item.id
        activePopupContainer = container
        isManagePopover = false
        pop.show(relativeTo: anchorView.bounds, of: anchorView, preferredEdge: .maxY)
    }

    func showManageExtensionsPopover(
        relativeTo anchorView: NSView,
        extensions: [BrowserExtensionItem],
        isDark: Bool,
        isHiddenInToolbar: ((String) -> Bool)? = nil
    ) {
        closeActivePopoverImmediately()

        let w: CGFloat = 356
        let rowH: CGFloat = 52
        let listH = max(72, min(260, CGFloat(max(1, extensions.count)) * rowH))
        let totalH: CGFloat = 44 + listH + 54

        let root = FlippedExtensionPopoverView(frame: NSRect(x: 0, y: 0, width: w, height: totalH))
        root.wantsLayer = true

        let titleLbl = NSTextField(labelWithString: "Extensions")
        titleLbl.font = NSFont.systemFont(ofSize: 13.5, weight: .semibold)
        titleLbl.textColor = isDark ? .white : NSColor(white: 0.12, alpha: 1.0)
        titleLbl.frame = NSRect(x: 16, y: 12, width: w - 140, height: 18)
        root.addSubview(titleLbl)

        let storeBtn = NSButton(title: "Web Store", target: self, action: #selector(handleOpenStore))
        storeBtn.bezelStyle = .rounded
        storeBtn.controlSize = .small
        storeBtn.frame = NSRect(x: w - 98, y: 9, width: 84, height: 22)
        root.addSubview(storeBtn)

        let sep1 = NSView(frame: NSRect(x: 0, y: 40, width: w, height: 0.5))
        sep1.wantsLayer = true
        sep1.layer?.backgroundColor = (isDark ? NSColor.white.withAlphaComponent(0.12) : NSColor.black.withAlphaComponent(0.10)).cgColor
        root.addSubview(sep1)

        if extensions.isEmpty {
            let empty = NSTextField(labelWithString: "No extensions installed.\nInstall MV3 extensions from Chrome Web Store or Load Unpacked.")
            empty.maximumNumberOfLines = 2
            empty.alignment = .center
            empty.font = NSFont.systemFont(ofSize: 12.0, weight: .regular)
            empty.textColor = isDark ? NSColor.white.withAlphaComponent(0.60) : .secondaryLabelColor
            empty.frame = NSRect(x: 20, y: 56, width: w - 40, height: 38)
            root.addSubview(empty)
        } else {
            let scroll = NSScrollView(frame: NSRect(x: 0, y: 41, width: w, height: listH))
            scroll.drawsBackground = false
            scroll.hasVerticalScroller = true
            scroll.autohidesScrollers = true
            scroll.borderType = .noBorder

            let doc = FlippedExtensionPopoverView(frame: NSRect(x: 0, y: 0, width: w, height: max(listH, CGFloat(extensions.count) * rowH)))
            for (idx, ext) in extensions.enumerated() {
                let row = FlippedExtensionPopoverView(frame: NSRect(x: 0, y: CGFloat(idx) * rowH, width: w, height: rowH))
                let icon = NSImageView(frame: NSRect(x: 14, y: 12, width: 28, height: 28))
                icon.imageScaling = .scaleProportionallyDown
                icon.image = ext.icon ?? AssetLoader.shared.symbol(named: "puzzlepiece.extension.fill", pointSize: 20, weight: .regular)
                row.addSubview(icon)

                let nameLbl = NSTextField(labelWithString: ext.name)
                nameLbl.font = NSFont.systemFont(ofSize: 12.5, weight: .semibold)
                nameLbl.textColor = isDark ? .white : NSColor(white: 0.12, alpha: 1.0)
                nameLbl.lineBreakMode = .byTruncatingTail
                nameLbl.frame = NSRect(x: 50, y: 9, width: w - 166, height: 17)
                row.addSubview(nameLbl)

                let verLbl = NSTextField(labelWithString: "Version \(ext.version.isEmpty ? "1.0" : ext.version)")
                verLbl.font = NSFont.systemFont(ofSize: 11.0, weight: .regular)
                verLbl.textColor = isDark ? NSColor.white.withAlphaComponent(0.55) : .secondaryLabelColor
                verLbl.frame = NSRect(x: 50, y: 27, width: w - 166, height: 15)
                row.addSubview(verLbl)

                let isPinned = !(isHiddenInToolbar?(ext.id) ?? false)
                let pinBtn = NSButton(frame: NSRect(x: w - 108, y: 15, width: 26, height: 22))
                pinBtn.bezelStyle = .rounded
                pinBtn.controlSize = .small
                pinBtn.setButtonType(.toggle)
                pinBtn.state = isPinned ? .on : .off
                pinBtn.image = AssetLoader.shared.symbol(named: isPinned ? "pin.fill" : "pin.slash", pointSize: 11.0, weight: .medium)
                pinBtn.imagePosition = .imageOnly
                pinBtn.contentTintColor = isPinned ? .controlAccentColor : .secondaryLabelColor
                pinBtn.toolTip = isPinned ? "Hide from Toolbar" : "Show in Toolbar"
                pinBtn.identifier = NSUserInterfaceItemIdentifier(ext.id)
                pinBtn.target = self
                pinBtn.action = #selector(handleToggleToolbarPin(_:))
                row.addSubview(pinBtn)

                let remBtn = NSButton(title: "Remove", target: self, action: #selector(handleRemoveRow(_:)))
                remBtn.bezelStyle = .rounded
                remBtn.controlSize = .small
                remBtn.identifier = NSUserInterfaceItemIdentifier(ext.id)
                remBtn.frame = NSRect(x: w - 76, y: 15, width: 64, height: 22)
                row.addSubview(remBtn)

                doc.addSubview(row)
            }
            scroll.documentView = doc
            root.addSubview(scroll)
        }

        let sep2 = NSView(frame: NSRect(x: 0, y: totalH - 46, width: w, height: 0.5))
        sep2.wantsLayer = true
        sep2.layer?.backgroundColor = (isDark ? NSColor.white.withAlphaComponent(0.12) : NSColor.black.withAlphaComponent(0.10)).cgColor
        root.addSubview(sep2)

        let loadUnpackedBtn = NSButton(title: "Load Unpacked…", target: self, action: #selector(handleLoadUnpacked))
        loadUnpackedBtn.bezelStyle = .rounded
        loadUnpackedBtn.controlSize = .small
        loadUnpackedBtn.frame = NSRect(x: 14, y: totalH - 34, width: 144, height: 24)
        root.addSubview(loadUnpackedBtn)

        let crxBtn = NSButton(title: "Install .crx…", target: self, action: #selector(handleInstallCRX))
        crxBtn.bezelStyle = .rounded
        crxBtn.controlSize = .small
        crxBtn.frame = NSRect(x: w - 130, y: totalH - 34, width: 116, height: 24)
        root.addSubview(crxBtn)

        let pop = NSPopover()
        pop.behavior = .transient
        pop.animates = true
        pop.delegate = self
        pop.appearance = NSAppearance(named: isDark ? .darkAqua : .aqua)
        let vc = NSViewController()
        vc.view = root
        pop.contentViewController = vc
        pop.contentSize = root.frame.size

        activePopover = pop
        activeExtensionID = nil
        isManagePopover = true

        pop.show(relativeTo: anchorView.bounds, of: anchorView, preferredEdge: .maxY)
    }

    private func buildNoPopupFallbackView(item: BrowserExtensionItem, width: CGFloat, isDark: Bool) -> NSView {
        let v = FlippedExtensionPopoverView(frame: NSRect(x: 0, y: 0, width: width, height: 112))
        let name = NSTextField(labelWithString: item.name)
        name.font = NSFont.systemFont(ofSize: 13.5, weight: .semibold)
        name.textColor = isDark ? .white : .black
        name.frame = NSRect(x: 16, y: 14, width: width - 32, height: 18)
        v.addSubview(name)

        let desc = NSTextField(wrappingLabelWithString: "Version \(item.version) is active on this page.")
        desc.font = NSFont.systemFont(ofSize: 12.0, weight: .regular)
        desc.textColor = isDark ? NSColor.white.withAlphaComponent(0.65) : .secondaryLabelColor
        desc.frame = NSRect(x: 16, y: 38, width: width - 32, height: 34)
        v.addSubview(desc)

        let remBtn = NSButton(title: "Remove Extension", target: self, action: #selector(handleRemoveRow(_:)))
        remBtn.bezelStyle = .rounded
        remBtn.controlSize = .small
        remBtn.identifier = NSUserInterfaceItemIdentifier(item.id)
        remBtn.frame = NSRect(x: 16, y: 76, width: 140, height: 22)
        v.addSubview(remBtn)
        return v
    }

    @objc private func handleLoadUnpacked() {
        closeActivePopoverImmediately()
        onLoadUnpackedRequested?()
    }

    @objc private func handleInstallCRX() {
        closeActivePopoverImmediately()
        onInstallCRXRequested?()
    }

    @objc private func handleOpenStore() {
        closeActivePopoverImmediately()
        onOpenChromeWebStore?()
    }

    @objc private func handleRemoveRow(_ sender: NSButton) {
        guard let extID = sender.identifier?.rawValue, !extID.isEmpty else { return }
        closeActivePopoverImmediately()
        onRemoveExtension?(extID)
    }

    @objc private func handleToggleToolbarPin(_ sender: NSButton) {
        guard let extID = sender.identifier?.rawValue, !extID.isEmpty else { return }
        let showInToolbar = (sender.state == .on)
        sender.image = AssetLoader.shared.symbol(named: showInToolbar ? "pin.fill" : "pin.slash", pointSize: 11.0, weight: .medium)
        sender.contentTintColor = showInToolbar ? .controlAccentColor : .secondaryLabelColor
        sender.toolTip = showInToolbar ? "Hide from Toolbar" : "Show in Toolbar"
        onToggleToolbarPin?(extID, showInToolbar)
    }

    func popoverDidClose(_ notification: Notification) {
        guard let closedPop = notification.object as? NSPopover,
              closedPop === activePopover else {
            return
        }
        if let extID = activeExtensionID, !isManagePopover {
            onCloseExtensionPopup?(extID)
        }
        activePopover = nil
        activeExtensionID = nil
        activePopupContainer = nil
        isManagePopover = false
    }
}

private final class FlippedExtensionPopoverView: NSView {
    override var isFlipped: Bool { true }
}
