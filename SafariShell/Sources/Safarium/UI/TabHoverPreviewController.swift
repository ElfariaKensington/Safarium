import AppKit
import QuartzCore

/// Native macOS 27 Tahoe Safari Tab Hover Preview Card (1:1 layout):
/// - Full-bleed edge-to-edge top-anchored live page snapshot inside an `18 pt` continuous-corner floating card
/// - Translucent frosted glass footer band overlaid along the bottom edge showing title + domain (no favicon)
final class TabHoverPreviewController {

    struct PreviewItem {
        let tabID: String
        let title: String
        let domain: String
        let favicon: NSImage?
        let snapshot: NSImage?
        let isStartPage: Bool
        let canClose: Bool

        init(
            tabID: String,
            title: String,
            domain: String,
            favicon: NSImage?,
            snapshot: NSImage?,
            isStartPage: Bool,
            canClose: Bool = false
        ) {
            self.tabID = tabID
            self.title = title
            self.domain = domain
            self.favicon = favicon
            self.snapshot = snapshot
            self.isStartPage = isStartPage
            self.canClose = canClose
        }
    }

    enum Placement {
        /// Centered below the hovered tab in Compact / Separate tab bars.
        case below(anchorView: NSView)
        /// Placed beside the hovered tab in the Vertical tab rail.
        case belowVerticalPill(anchorView: NSView, railRightXInWindow: CGFloat)

        var anchorView: NSView {
            switch self {
            case .below(let anchorView), .belowVerticalPill(let anchorView, _):
                return anchorView
            }
        }
    }

    var onCloseTab: ((String) -> Void)?
    var onSelectTab: ((String) -> Void)?

    static let cardWidth: CGFloat = 276.0
    static let cardHeight: CGFloat = 224.0
    private static let footerHeight: CGFloat = 60.0
    private static let cornerRadius: CGFloat = 18.0
    private static let initialHoverDelay: TimeInterval = 0.65
    private static let verticalHoverDelay: TimeInterval = 0.12
    private static let switchHoverDelay: TimeInterval = 0.04

    var panel: NSPanel?
    private var rootCardView: PreviewInteractiveCardView?
    private var borderOverlayView: NSView?
    private var thumbnailView: TopAnchoredSnapshotView?
    var placeholderView: NSView?
    var placeholderIcon: NSImageView?
    private var footerBlurView: NSVisualEffectView?
    private var footerTintView: NSView?
    private var footerTopHairline: NSView?
    private var closeButton: PreviewCloseButton?
    private var titleTrailingToCloseConstraint: NSLayoutConstraint?
    private var titleTrailingToEdgeConstraint: NSLayoutConstraint?
    var titleLabel: NSTextField?
    var domainLabel: NSTextField?

    private weak var hostWindow: NSWindow?
    private weak var anchorView: NSView?
    private var requireKeyWindow: Bool = false
    var currentTabID: String?
    var pendingTabID: String?
    private var isPointerInCard: Bool = false
    private var showWorkItem: DispatchWorkItem?
    private var hideWorkItem: DispatchWorkItem?
    private var watchdogTimer: Timer?
    private var localEventMonitor: Any?
    private var presentationGeneration: UInt64 = 0
    private var isDark: Bool = false
    var pointerLocationProvider: () -> NSPoint = { NSEvent.mouseLocation }

    deinit {
        stopDismissMonitors()
        dismiss(animated: false)
    }

    func hoverEntered(
        item: PreviewItem,
        placement: Placement,
        in window: NSWindow,
        isDark: Bool
    ) {
        hideWorkItem?.cancel()
        hideWorkItem = nil
        showWorkItem?.cancel()
        showWorkItem = nil

        self.hostWindow = window
        self.anchorView = placement.anchorView
        self.requireKeyWindow = window.isKeyWindow
        self.isDark = isDark
        self.pendingTabID = item.tabID

        let alreadyVisible = (panel?.isVisible == true && panel?.alphaValue ?? 0 > 0.1)
        let isVertical: Bool
        if case .belowVerticalPill = placement { isVertical = true } else { isVertical = false }
        let delay = alreadyVisible ? Self.switchHoverDelay : (isVertical ? Self.verticalHoverDelay : Self.initialHoverDelay)

        let work = DispatchWorkItem { [weak self, weak window] in
            guard let self, let window, self.pendingTabID == item.tabID,
                  window.isVisible, !window.isMiniaturized,
                  (!self.requireKeyWindow || window.isKeyWindow),
                  let anchor = self.anchorView,
                  self.isPointerInside(view: anchor, in: window, slop: 2.0) else {
                self?.pendingTabID = nil
                self?.showWorkItem = nil
                if self?.currentTabID == nil {
                    self?.stopDismissMonitors()
                }
                return
            }
            self.present(item: item, placement: placement, in: window, isDark: isDark, glide: alreadyVisible)
        }
        showWorkItem = work
        startDismissMonitors()
        if delay <= 0.001 {
            work.perform()
        } else {
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
        }
    }

    /// A snapshot that arrived after the card opened (a tab that has never been on screen gets captured on demand).
    func updateSnapshot(tabID: String, image: NSImage) {
        guard currentTabID == tabID, let thumbnailView else { return }
        thumbnailView.image = image
        thumbnailView.isHidden = false
        placeholderView?.isHidden = true
    }

    func hoverExited(tabID: String) {
        if pendingTabID == tabID {
            pendingTabID = nil
            showWorkItem?.cancel()
            showWorkItem = nil
            if currentTabID == nil {
                stopDismissMonitors()
            }
        }
        guard currentTabID == tabID else { return }
        scheduleDismissIfPointerOutside()
    }

    private func scheduleDismissIfPointerOutside() {
        hideWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, self.pendingTabID == nil, !self.isPointerInCard else { return }
            if let window = self.hostWindow,
               let anchor = self.anchorView,
               let currentID = self.currentTabID,
               !currentID.isEmpty,
               self.isPointerInside(view: anchor, in: window, slop: 1.0) {
                return
            }
            self.dismiss(animated: true)
        }
        hideWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.14, execute: work)
    }

    func dismiss(animated: Bool = false) {
        presentationGeneration &+= 1
        let gen = presentationGeneration
        showWorkItem?.cancel()
        showWorkItem = nil
        hideWorkItem?.cancel()
        hideWorkItem = nil
        stopDismissMonitors()
        pendingTabID = nil
        currentTabID = nil
        anchorView = nil
        requireKeyWindow = false
        isPointerInCard = false

        guard let p = panel else { return }
        if animated && !MotionPreference.reduced && p.isVisible && p.alphaValue > 0.05 {
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = 0.15
                ctx.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                p.animator().alphaValue = 0.0
            }, completionHandler: { [weak self, weak p] in
                guard let self, let p else { return }
                if self.currentTabID == nil && self.presentationGeneration == gen {
                    p.parent?.removeChildWindow(p)
                    p.orderOut(nil)
                }
            })
        } else {
            p.parent?.removeChildWindow(p)
            p.orderOut(nil)
            p.alphaValue = 0.0
        }
    }

    func validateHoverState() {
        if currentTabID == nil {
            guard pendingTabID != nil else {
                stopDismissMonitors()
                return
            }
            guard let window = hostWindow,
                  window.isVisible,
                  !window.isMiniaturized,
                  (!requireKeyWindow || window.isKeyWindow),
                  let anchor = anchorView,
                  isPointerInside(view: anchor, in: window, slop: 2.0) else {
                pendingTabID = nil
                showWorkItem?.cancel()
                showWorkItem = nil
                anchorView = nil
                stopDismissMonitors()
                return
            }
            return
        }

        guard let window = hostWindow,
              window.isVisible,
              !window.isMiniaturized,
              (!requireKeyWindow || window.isKeyWindow),
              let anchor = anchorView,
              anchor.window === window,
              !anchor.isHiddenOrHasHiddenAncestor else {
            dismiss(animated: false)
            return
        }

        let inAnchor = isPointerInside(view: anchor, in: window, slop: 2.0)
        let inCard = isPointerInsidePanel(slop: 2.0)
        isPointerInCard = inCard

        if inCard {
            hideWorkItem?.cancel()
            hideWorkItem = nil
        } else if !inAnchor && hideWorkItem == nil && pendingTabID == nil {
            scheduleDismissIfPointerOutside()
        }
    }

    private func isPointerInside(view: NSView, in window: NSWindow, slop: CGFloat) -> Bool {
        guard view.window === window, !view.isHiddenOrHasHiddenAncestor,
              window.isVisible, !window.isMiniaturized else { return false }
        let inWin = view.convert(view.bounds, to: nil)
        let onScreen = window.convertToScreen(inWin)
        return onScreen.insetBy(dx: -slop, dy: -slop).contains(pointerLocationProvider())
    }

    private func isPointerInsidePanel(slop: CGFloat) -> Bool {
        guard let p = panel, p.isVisible, p.alphaValue > 0.05 else { return false }
        return p.frame.insetBy(dx: -slop, dy: -slop).contains(pointerLocationProvider())
    }

    private func startDismissMonitors() {
        if watchdogTimer == nil {
            let timer = Timer(timeInterval: 0.12, repeats: true) { [weak self] _ in
                self?.validateHoverState()
            }
            timer.tolerance = 0.04
            RunLoop.main.add(timer, forMode: .common)
            watchdogTimer = timer
        }
        if localEventMonitor == nil {
            localEventMonitor = NSEvent.addLocalMonitorForEvents(
                matching: [.mouseMoved, .leftMouseDown, .rightMouseDown, .otherMouseDown, .scrollWheel, .keyDown]
            ) { [weak self] event in
                guard let self else { return event }
                switch event.type {
                case .leftMouseDown, .rightMouseDown, .otherMouseDown:
                    if self.currentTabID != nil && self.isPointerInsidePanel(slop: 1.0) {
                        return event
                    }
                    self.dismiss(animated: false)
                case .scrollWheel, .keyDown:
                    self.dismiss(animated: false)
                case .mouseMoved:
                    self.validateHoverState()
                default:
                    break
                }
                return event
            }
        }
    }

    private func stopDismissMonitors() {
        watchdogTimer?.invalidate()
        watchdogTimer = nil
        if let monitor = localEventMonitor {
            NSEvent.removeMonitor(monitor)
            localEventMonitor = nil
        }
    }

    // MARK: - Presentation & Layout

    private func present(
        item: PreviewItem,
        placement: Placement,
        in window: NSWindow,
        isDark: Bool,
        glide: Bool
    ) {
        let cardSize = NSSize(width: Self.cardWidth, height: Self.cardHeight)
        ensurePanel(size: cardSize)
        guard let panel else { return }

        presentationGeneration &+= 1
        pendingTabID = nil
        showWorkItem = nil
        anchorView = placement.anchorView
        currentTabID = item.tabID
        populate(item: item, isDark: isDark)
        startDismissMonitors()

        let targetFrame = computePanelFrame(cardSize: cardSize, placement: placement, parentWindow: window)

        if panel.parent !== window {
            panel.parent?.removeChildWindow(panel)
            panel.setFrame(targetFrame, display: true)
            window.addChildWindow(panel, ordered: .above)
            if MotionPreference.reduced {
                panel.alphaValue = 1.0
                panel.orderFront(nil)
            } else {
                panel.alphaValue = 0.0
                panel.orderFront(nil)
                NSAnimationContext.runAnimationGroup { ctx in
                    ctx.duration = 0.10
                    ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                    panel.animator().alphaValue = 1.0
                }
            }
        } else if glide && !MotionPreference.reduced && panel.isVisible && panel.alphaValue > 0.1 {
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.15
                ctx.timingFunction = SafariMetrics.tabReflowTimingFunction()
                panel.animator().setFrame(targetFrame, display: true)
                panel.animator().alphaValue = 1.0
            }
        } else {
            panel.setFrame(targetFrame, display: true)
            panel.orderFront(nil)
            if MotionPreference.reduced {
                panel.alphaValue = 1.0
            } else {
                NSAnimationContext.runAnimationGroup { ctx in
                    ctx.duration = 0.10
                    ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                    panel.animator().alphaValue = 1.0
                }
            }
        }
    }

    func computePanelFrame(
        cardSize: NSSize,
        placement: Placement,
        parentWindow: NSWindow
    ) -> NSRect {
        let screenFrame = (parentWindow.screen ?? NSScreen.main)?.visibleFrame
            ?? NSRect(x: 0, y: 0, width: 1440, height: 900)
        let margin: CGFloat = 10.0

        var x: CGFloat
        var y: CGFloat

        switch placement {
        case .below(let anchorView):
            let inWin = anchorView.convert(anchorView.bounds, to: nil)
            let onScreen = parentWindow.convertToScreen(inWin)
            x = round(onScreen.midX - cardSize.width * 0.5)
            y = round(onScreen.minY - 6.0 - cardSize.height)

        case .belowVerticalPill(let anchorView, let railRightXInWindow):
            let inWin = anchorView.convert(anchorView.bounds, to: nil)
            let onScreen = parentWindow.convertToScreen(inWin)
            let railEdgeOnScreen = parentWindow.convertToScreen(NSRect(x: railRightXInWindow, y: 0, width: 0, height: 0)).origin.x
            x = round(railEdgeOnScreen + 4.0)
            y = round(onScreen.midY - cardSize.height * 0.5)
        }

        x = max(screenFrame.minX + margin, min(screenFrame.maxX - cardSize.width - margin, x))
        y = max(screenFrame.minY + margin, min(screenFrame.maxY - cardSize.height - margin, y))
        return NSRect(x: x, y: y, width: cardSize.width, height: cardSize.height)
    }

    func ensurePanel(size: NSSize) {
        if panel != nil { return }

        let p = NSPanel(
            contentRect: NSRect(origin: .zero, size: size),
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        p.isOpaque = false
        p.backgroundColor = .clear
        p.hasShadow = true
        p.ignoresMouseEvents = false
        p.level = .floating
        p.collectionBehavior = [.transient, .ignoresCycle]
        p.alphaValue = 0.0

        // Rounded full-bleed interactive card root
        let card = PreviewInteractiveCardView(frame: NSRect(origin: .zero, size: size))
        card.wantsLayer = true
        card.layer?.cornerRadius = Self.cornerRadius
        card.layer?.cornerCurve = .continuous
        card.layer?.masksToBounds = true
        card.onHoverChanged = { [weak self] inside in
            guard let self else { return }
            self.isPointerInCard = inside
            if inside {
                self.hideWorkItem?.cancel()
                self.hideWorkItem = nil
            } else {
                self.scheduleDismissIfPointerOutside()
            }
        }
        card.onCardClick = { [weak self] in
            guard let self, let id = self.currentTabID else { return }
            self.dismiss(animated: false)
            self.onSelectTab?(id)
        }

        // Full-bleed top-anchored webpage snapshot spanning the entire card
        let thumb = TopAnchoredSnapshotView()
        thumb.translatesAutoresizingMaskIntoConstraints = false
        thumb.bottomInset = Self.footerHeight
        card.addSubview(thumb)

        // Fallback placeholder when snapshot is not yet captured
        let ph = NSView()
        ph.translatesAutoresizingMaskIntoConstraints = false
        ph.wantsLayer = true
        let phIcon = NSImageView()
        phIcon.translatesAutoresizingMaskIntoConstraints = false
        phIcon.imageScaling = .scaleProportionallyDown
        ph.addSubview(phIcon)
        card.addSubview(ph)

        // Bottom frosted glass overlay band (matches Tahoe Safari's bottom title+domain band 1:1)
        let footerBlur = NSVisualEffectView()
        footerBlur.translatesAutoresizingMaskIntoConstraints = false
        footerBlur.material = .popover
        footerBlur.blendingMode = .behindWindow
        footerBlur.state = .active
        footerBlur.wantsLayer = true
        card.addSubview(footerBlur)

        let footerTint = NSView()
        footerTint.translatesAutoresizingMaskIntoConstraints = false
        footerTint.wantsLayer = true
        footerBlur.addSubview(footerTint)

        let hairline = NSView()
        hairline.translatesAutoresizingMaskIntoConstraints = false
        hairline.wantsLayer = true
        footerBlur.addSubview(hairline)

        let titleLbl = NSTextField(labelWithString: "")
        titleLbl.translatesAutoresizingMaskIntoConstraints = false
        titleLbl.font = NSFont.systemFont(ofSize: 13.5, weight: .medium)
        titleLbl.lineBreakMode = .byTruncatingTail
        titleLbl.maximumNumberOfLines = 1
        titleLbl.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        footerBlur.addSubview(titleLbl)

        let domLbl = NSTextField(labelWithString: "")
        domLbl.translatesAutoresizingMaskIntoConstraints = false
        domLbl.font = NSFont.systemFont(ofSize: 12.0, weight: .regular)
        domLbl.lineBreakMode = .byTruncatingTail
        domLbl.maximumNumberOfLines = 1
        domLbl.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        footerBlur.addSubview(domLbl)

        let closeBtn = PreviewCloseButton()
        closeBtn.translatesAutoresizingMaskIntoConstraints = false
        closeBtn.onClick = { [weak self] in
            guard let self, let id = self.currentTabID else { return }
            self.dismiss(animated: false)
            self.onCloseTab?(id)
        }
        footerBlur.addSubview(closeBtn)

        // Crisp 0.5pt outer glass rim sitting above both thumbnail and footer
        let borderOverlay = NSView()
        borderOverlay.translatesAutoresizingMaskIntoConstraints = false
        borderOverlay.wantsLayer = true
        borderOverlay.layer?.cornerRadius = Self.cornerRadius
        borderOverlay.layer?.cornerCurve = .continuous
        borderOverlay.layer?.borderWidth = 0.5
        borderOverlay.layer?.backgroundColor = NSColor.clear.cgColor
        card.addSubview(borderOverlay)

        let titleTrailingToClose = titleLbl.trailingAnchor.constraint(equalTo: closeBtn.leadingAnchor, constant: -8)
        let titleTrailingToEdge = titleLbl.trailingAnchor.constraint(equalTo: footerBlur.trailingAnchor, constant: -15)
        titleTrailingToClose.isActive = false
        titleTrailingToEdge.isActive = true

        NSLayoutConstraint.activate([
            thumb.leadingAnchor.constraint(equalTo: card.leadingAnchor),
            thumb.trailingAnchor.constraint(equalTo: card.trailingAnchor),
            thumb.topAnchor.constraint(equalTo: card.topAnchor),
            thumb.bottomAnchor.constraint(equalTo: card.bottomAnchor),

            ph.leadingAnchor.constraint(equalTo: card.leadingAnchor),
            ph.trailingAnchor.constraint(equalTo: card.trailingAnchor),
            ph.topAnchor.constraint(equalTo: card.topAnchor),
            ph.bottomAnchor.constraint(equalTo: card.bottomAnchor),

            phIcon.centerXAnchor.constraint(equalTo: ph.centerXAnchor),
            phIcon.centerYAnchor.constraint(equalTo: ph.centerYAnchor, constant: -Self.footerHeight * 0.45),
            phIcon.widthAnchor.constraint(equalToConstant: 36),
            phIcon.heightAnchor.constraint(equalToConstant: 36),

            footerBlur.leadingAnchor.constraint(equalTo: card.leadingAnchor),
            footerBlur.trailingAnchor.constraint(equalTo: card.trailingAnchor),
            footerBlur.bottomAnchor.constraint(equalTo: card.bottomAnchor),
            footerBlur.heightAnchor.constraint(equalToConstant: Self.footerHeight),

            footerTint.leadingAnchor.constraint(equalTo: footerBlur.leadingAnchor),
            footerTint.trailingAnchor.constraint(equalTo: footerBlur.trailingAnchor),
            footerTint.topAnchor.constraint(equalTo: footerBlur.topAnchor),
            footerTint.bottomAnchor.constraint(equalTo: footerBlur.bottomAnchor),

            hairline.leadingAnchor.constraint(equalTo: footerBlur.leadingAnchor),
            hairline.trailingAnchor.constraint(equalTo: footerBlur.trailingAnchor),
            hairline.topAnchor.constraint(equalTo: footerBlur.topAnchor),
            hairline.heightAnchor.constraint(equalToConstant: 0.5),

            closeBtn.trailingAnchor.constraint(equalTo: footerBlur.trailingAnchor, constant: -12),
            closeBtn.centerYAnchor.constraint(equalTo: footerBlur.centerYAnchor),
            closeBtn.widthAnchor.constraint(equalToConstant: 24),
            closeBtn.heightAnchor.constraint(equalToConstant: 24),

            titleLbl.leadingAnchor.constraint(equalTo: footerBlur.leadingAnchor, constant: 15),
            titleLbl.topAnchor.constraint(equalTo: footerBlur.topAnchor, constant: 12),

            domLbl.leadingAnchor.constraint(equalTo: titleLbl.leadingAnchor),
            domLbl.trailingAnchor.constraint(equalTo: titleLbl.trailingAnchor),
            domLbl.topAnchor.constraint(equalTo: titleLbl.bottomAnchor, constant: 2),

            borderOverlay.leadingAnchor.constraint(equalTo: card.leadingAnchor),
            borderOverlay.trailingAnchor.constraint(equalTo: card.trailingAnchor),
            borderOverlay.topAnchor.constraint(equalTo: card.topAnchor),
            borderOverlay.bottomAnchor.constraint(equalTo: card.bottomAnchor)
        ])

        p.contentView = card

        self.panel = p
        self.rootCardView = card
        self.borderOverlayView = borderOverlay
        self.thumbnailView = thumb
        self.placeholderView = ph
        self.placeholderIcon = phIcon
        self.footerBlurView = footerBlur
        self.footerTintView = footerTint
        self.footerTopHairline = hairline
        self.closeButton = closeBtn
        self.titleTrailingToCloseConstraint = titleTrailingToClose
        self.titleTrailingToEdgeConstraint = titleTrailingToEdge
        self.titleLabel = titleLbl
        self.domainLabel = domLbl
    }

    func populate(item: PreviewItem, isDark: Bool) {
        let appearance = NSAppearance(named: isDark ? .darkAqua : .aqua)
        panel?.appearance = appearance
        footerBlurView?.appearance = appearance
        footerBlurView?.material = isDark ? .hudWindow : .popover

        closeButton?.isHidden = !item.canClose
        closeButton?.apply(isDark: isDark)
        titleTrailingToCloseConstraint?.isActive = item.canClose
        titleTrailingToEdgeConstraint?.isActive = !item.canClose

        let cleanTitle = item.isStartPage ? "Start Page" : (item.title.isEmpty ? item.domain : item.title)
        titleLabel?.stringValue = cleanTitle
        domainLabel?.stringValue = item.isStartPage ? "Favorites & Recently Viewed" : item.domain

        titleLabel?.textColor = isDark ? NSColor.white.withAlphaComponent(0.95) : NSColor(white: 0.10, alpha: 1.0)
        domainLabel?.textColor = isDark ? NSColor.white.withAlphaComponent(0.58) : NSColor(white: 0.42, alpha: 1.0)

        footerTintView?.layer?.backgroundColor = (isDark
            ? NSColor(srgbRed: 0.13, green: 0.135, blue: 0.15, alpha: 0.62)
            : NSColor(srgbRed: 0.98, green: 0.985, blue: 1.0, alpha: 0.68)).cgColor
        footerTopHairline?.layer?.backgroundColor = (isDark
            ? NSColor.white.withAlphaComponent(0.10)
            : NSColor.black.withAlphaComponent(0.06)).cgColor
        borderOverlayView?.layer?.borderColor = (isDark
            ? NSColor.white.withAlphaComponent(0.18)
            : NSColor.black.withAlphaComponent(0.12)).cgColor

        if let snap = item.snapshot {
            thumbnailView?.image = snap
            thumbnailView?.isHidden = false
            placeholderView?.isHidden = true
        } else {
            thumbnailView?.image = nil
            thumbnailView?.isHidden = true
            placeholderView?.isHidden = false
            placeholderView?.layer?.backgroundColor = (isDark
                ? NSColor(srgbRed: 0.16, green: 0.165, blue: 0.18, alpha: 0.96)
                : NSColor(srgbRed: 0.95, green: 0.955, blue: 0.97, alpha: 0.96)).cgColor
            if let fav = item.favicon, !item.isStartPage {
                placeholderIcon?.image = fav
                placeholderIcon?.contentTintColor = nil
            } else {
                placeholderIcon?.image = NSImage(
                    systemSymbolName: item.isStartPage ? "safari" : "globe",
                    accessibilityDescription: nil
                )?.withSymbolConfiguration(.init(pointSize: 30, weight: .light))
                placeholderIcon?.contentTintColor = isDark ? NSColor.white.withAlphaComponent(0.42) : NSColor.black.withAlphaComponent(0.32)
            }
        }
    }
}

/// Aspect-fill top-anchored snapshot renderer so page previews always display the top of the webpage cleanly.
private final class TopAnchoredSnapshotView: NSView {
    var image: NSImage? {
        didSet { needsDisplay = true }
    }
    /// Height covered by the title footer at the bottom of the card.
    var bottomInset: CGFloat = 0 {
        didSet { if oldValue != bottomInset { needsDisplay = true } }
    }

    override func draw(_ dirtyRect: NSRect) {
        guard let image else { return }
        let imgSize = image.size
        guard imgSize.width > 1, imgSize.height > 1 else { return }

        // Fit the page's full width (top anchored); only crop sideways when the page would not even reach the
        // footer. Whatever is left under the frosted footer continues the page's bottom row.
        let visibleHeight = max(1, bounds.height - bottomInset)
        let scale = max(bounds.width / imgSize.width, visibleHeight / imgSize.height)
        let drawW = imgSize.width * scale
        let drawH = imgSize.height * scale
        let drawX = (bounds.width - drawW) * 0.5
        // Non-flipped AppKit coordinates: pin the TOP of the snapshot (`maxY`) to `bounds.maxY`
        let drawY = bounds.height - drawH

        NSGraphicsContext.current?.imageInterpolation = .high
        image.draw(
            in: NSRect(x: drawX, y: drawY, width: drawW, height: drawH),
            from: NSRect(origin: .zero, size: imgSize),
            operation: .sourceOver,
            fraction: 1.0
        )
        if drawY > 0 {
            image.draw(
                in: NSRect(x: drawX, y: 0, width: drawW, height: drawY),
                from: NSRect(x: 0, y: 0, width: imgSize.width, height: min(1, imgSize.height)),
                operation: .sourceOver,
                fraction: 1.0
            )
        }
    }
}

private final class PreviewInteractiveCardView: NSView {
    var onHoverChanged: ((Bool) -> Void)?
    var onCardClick: (() -> Void)?
    private var tracking: NSTrackingArea?

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let tracking { removeTrackingArea(tracking) }
        let ta = NSTrackingArea(
            rect: bounds,
            options: [.mouseEnteredAndExited, .activeAlways, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(ta)
        tracking = ta
    }

    override func mouseEntered(with event: NSEvent) {
        onHoverChanged?(true)
    }

    override func mouseExited(with event: NSEvent) {
        onHoverChanged?(false)
    }

    override func mouseDown(with event: NSEvent) {
        onCardClick?()
    }
}

private final class PreviewCloseButton: NSView {
    var onClick: (() -> Void)?
    private let bgView = NSView()
    private let glyphView = NSImageView()
    private var tracking: NSTrackingArea?
    private var isHovered = false
    private var isDark = false

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true

        bgView.translatesAutoresizingMaskIntoConstraints = false
        bgView.wantsLayer = true
        bgView.layer?.cornerRadius = 11.0
        addSubview(bgView)

        glyphView.translatesAutoresizingMaskIntoConstraints = false
        glyphView.image = NSImage(systemSymbolName: "xmark", accessibilityDescription: "Close Tab")?
            .withSymbolConfiguration(.init(pointSize: 10.0, weight: .semibold))
        addSubview(glyphView)

        NSLayoutConstraint.activate([
            bgView.centerXAnchor.constraint(equalTo: centerXAnchor),
            bgView.centerYAnchor.constraint(equalTo: centerYAnchor),
            bgView.widthAnchor.constraint(equalToConstant: 22),
            bgView.heightAnchor.constraint(equalToConstant: 22),
            glyphView.centerXAnchor.constraint(equalTo: centerXAnchor),
            glyphView.centerYAnchor.constraint(equalTo: centerYAnchor)
        ])
        apply(isDark: false)
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let tracking { removeTrackingArea(tracking) }
        let ta = NSTrackingArea(
            rect: bounds,
            options: [.mouseEnteredAndExited, .activeAlways, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(ta)
        tracking = ta
    }

    override func mouseEntered(with event: NSEvent) {
        isHovered = true
        apply(isDark: isDark)
    }

    override func mouseExited(with event: NSEvent) {
        isHovered = false
        apply(isDark: isDark)
    }

    override func mouseDown(with event: NSEvent) {
        onClick?()
    }

    func apply(isDark: Bool) {
        self.isDark = isDark
        if isHovered {
            bgView.layer?.backgroundColor = (isDark ? NSColor.white.withAlphaComponent(0.18) : NSColor.black.withAlphaComponent(0.10)).cgColor
            glyphView.contentTintColor = isDark ? NSColor.white.withAlphaComponent(0.96) : NSColor(white: 0.10, alpha: 0.94)
        } else {
            bgView.layer?.backgroundColor = (isDark ? NSColor.white.withAlphaComponent(0.08) : NSColor.black.withAlphaComponent(0.05)).cgColor
            glyphView.contentTintColor = isDark ? NSColor.white.withAlphaComponent(0.68) : NSColor.black.withAlphaComponent(0.55)
        }
    }
}
