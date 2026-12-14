import AppKit
import QuartzCore

/// Native macOS Safari root viewport overlay scrollbar (`NSScroller` overlay geometry & physics).
///
/// Because `webContentHost` runs full-bleed behind the translucent toolbar (`y = 0 ..< windowHeight`),
/// Chromium's built-in root scrollbar would otherwise extend behind the toolbar when at the top (`scrollY = 0`).
/// Safarium suppresses the root CSS scrollbar (`html { scrollbar-width: none }`) and renders this native
/// AppKit overlay scroller pinned strictly from `toolbarStackHeight` down to the bottom of `contentStageView`:
/// - At `scrollY == 0`, the top of the thumb sits cleanly right below the toolbar (never under it).
/// - During top or bottom rubber-band overscroll (`ElasticScrollEngine`), the thumb stays pinned inside
///   the visible track below the toolbar and compresses smoothly just like WebKit / `NSScrollView`.
/// - Supports hover expansion, click-in-track paging, 120Hz thumb dragging, and macOS "Always show scroll bars".
final class WebViewportScrollerView: NSView {
    var onScrollToY: ((CGFloat) -> Void)?

    private let trackLayer = CALayer()
    private let thumbLayer = CALayer()
    private var trackingAreaRef: NSTrackingArea?
    private var autoHideTimer: DispatchSourceTimer?
    private var autoHideArmed: Bool = false
    private var lastAutoHideScheduleAt: CFTimeInterval = 0
    private var scrollerStyleObserver: NSObjectProtocol?

    private var scrollY: CGFloat = 0
    private var contentHeight: CGFloat = 0
    private var fullViewportHeight: CGFloat = 0
    private var topObscuredInset: CGFloat = 48
    private var overscrollY: CGFloat = 0
    private var pageScale: CGFloat = 1.0
    private var isDarkSurface: Bool = false
    private var isEligiblePage: Bool = false

    private var isVisibleState: Bool = false
    private var isHoverExpanded: Bool = false
    private var isDraggingThumb: Bool = false
    private var dragGrabOffsetFromThumbTop: CGFloat = 0

    static let stripWidth: CGFloat = 15.0
    private static let normalThumbWidth: CGFloat = 6.5
    private static let expandedThumbWidth: CGFloat = 10.5
    private static let trailingMargin: CGFloat = 2.5
    private static let verticalEndCapMargin: CGFloat = 2.5
    private static let minThumbLength: CGFloat = 26.0

    override var isFlipped: Bool { true }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.masksToBounds = false

        trackLayer.opacity = 0.0
        trackLayer.actions = [
            "bounds": NSNull(),
            "position": NSNull(),
            "cornerRadius": NSNull()
        ]
        layer?.addSublayer(trackLayer)

        thumbLayer.borderWidth = 0.5
        thumbLayer.opacity = 0.0
        thumbLayer.actions = [
            "bounds": NSNull(),
            "position": NSNull(),
            "cornerRadius": NSNull()
        ]
        layer?.addSublayer(thumbLayer)

        updateColors(animated: false)

        scrollerStyleObserver = NotificationCenter.default.addObserver(
            forName: NSScroller.preferredScrollerStyleDidChangeNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.prefersAlwaysVisible = NSScroller.preferredScrollerStyle == .legacy
            self?.refreshVisibilityForPreferredStyle()
        }
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

    deinit {
        autoHideTimer?.cancel()
        if let scrollerStyleObserver {
            NotificationCenter.default.removeObserver(scrollerStyleObserver)
        }
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let trackingAreaRef {
            removeTrackingArea(trackingAreaRef)
        }
        let area = NSTrackingArea(
            rect: bounds,
            options: [.mouseEnteredAndExited, .mouseMoved, .activeAlways, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(area)
        trackingAreaRef = area
    }

    override func layout() {
        super.layout()
        layoutScrollerLayers(animatedWidth: false)
    }

    /// Pass-through clicks to web content unless the scroller is currently visible (or legacy always-on)
    /// and the click lands inside the narrow right-edge scroller strip.
    override func hitTest(_ point: NSPoint) -> NSView? {
        let local = convert(point, from: superview)
        guard bounds.contains(local), canScroll, (isVisibleState || prefersAlwaysVisible) else {
            return nil
        }
        return self
    }

    // MARK: - Public Updates

    func setSurfaceDark(_ isDark: Bool) {
        guard isDark != isDarkSurface else { return }
        isDarkSurface = isDark
        updateColors(animated: true)
    }

    func setPageEligible(_ eligible: Bool) {
        guard eligible != isEligiblePage else { return }
        isEligiblePage = eligible
        if !eligible {
            hideImmediately()
        } else {
            layoutScrollerLayers(animatedWidth: false)
            refreshVisibilityForPreferredStyle()
        }
    }

    func updateMetrics(
        scrollY: CGFloat,
        contentHeight: CGFloat,
        viewportHeight: CGFloat,
        topObscuredInset: CGFloat,
        pageScale: CGFloat = 1.0,
        flashIfChanged: Bool
    ) {
        let clampedScrollY = max(0, scrollY)
        let clampedContentH = max(0, contentHeight)
        let clampedViewportH = max(1, viewportHeight)
        let clampedTopInset = max(0, topObscuredInset)
        let clampedScale = max(1.0, pageScale)

        let unchanged = abs(clampedScrollY - self.scrollY) < 0.05
            && abs(clampedContentH - self.contentHeight) < 0.5
            && abs(clampedViewportH - self.fullViewportHeight) < 0.5
            && abs(clampedTopInset - self.topObscuredInset) < 0.5
            && abs(clampedScale - self.pageScale) < 0.001
        if unchanged && !flashIfChanged {
            return
        }

        let prevScrollY = self.scrollY
        let prevContentH = self.contentHeight
        self.scrollY = clampedScrollY
        self.contentHeight = clampedContentH
        self.fullViewportHeight = clampedViewportH
        self.topObscuredInset = clampedTopInset
        self.pageScale = clampedScale

        // Keep the latest metrics, but do not commit hidden thumb geometry
        // on every zoom or pan. Returning to 1x changes the scale and relayouts.
        if !canScroll {
            if isVisibleState || isDraggingThumb || isHoverExpanded { hideImmediately() }
            return
        }
        if !unchanged {
            layoutScrollerLayers(animatedWidth: false)
        }
        if prefersAlwaysVisible {
            showScroller()
            return
        }
        if flashIfChanged && (abs(self.scrollY - prevScrollY) > 0.4 || abs(self.contentHeight - prevContentH) > 2.0 && prevContentH > 0) {
            flashScroller()
        }
    }

    func updateOverscrollY(_ overscroll: CGFloat) {
        guard abs(overscroll - overscrollY) > 0.05 else { return }
        overscrollY = overscroll
        layoutScrollerLayers(animatedWidth: false)
        if canScroll && abs(overscroll) > 0.5 {
            flashScroller()
        }
    }

    func flashScroller() {
        guard canScroll else { return }
        showScroller()
        scheduleAutoHide()
    }

    func hideImmediately() {
        cancelAutoHide()
        isVisibleState = false
        isHoverExpanded = false
        isDraggingThumb = false
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        thumbLayer.opacity = 0.0
        trackLayer.opacity = 0.0
        CATransaction.commit()
    }

    // MARK: - Mouse & Drag Interaction

    override func mouseEntered(with event: NSEvent) {
        guard canScroll, (isVisibleState || prefersAlwaysVisible) else { return }
        cancelAutoHide()
        setHoverExpanded(true)
    }

    override func mouseMoved(with event: NSEvent) {
        guard canScroll, (isVisibleState || prefersAlwaysVisible), !isHoverExpanded else { return }
        cancelAutoHide()
        setHoverExpanded(true)
    }

    override func mouseExited(with event: NSEvent) {
        guard !isDraggingThumb else { return }
        setHoverExpanded(false)
        if isVisibleState && !prefersAlwaysVisible {
            scheduleAutoHide(delay: 0.45)
        }
    }

    override func mouseDown(with event: NSEvent) {
        guard canScroll else { return }
        cancelAutoHide()
        let pt = convert(event.locationInWindow, from: nil)
        let geom = computeThumbGeometry()

        if pt.y >= geom.thumbY - 2 && pt.y <= geom.thumbY + geom.thumbH + 2 {
            // Direct thumb drag
            isDraggingThumb = true
            dragGrabOffsetFromThumbTop = pt.y - geom.thumbY
            setHoverExpanded(true)
            updateColors(animated: false)
        } else if geom.usableTrack > 1 {
            // Option-click jumps directly to clicked ratio; plain click pages toward cursor (macOS standard).
            let maxScroll = maxScrollOffset
            if event.modifierFlags.contains(.option) {
                let targetThumbTop = max(geom.minY, min(geom.maxY - geom.thumbH, pt.y - geom.thumbH * 0.5))
                let ratio = (targetThumbTop - geom.minY) / max(1, geom.usableTrack - geom.thumbH)
                onScrollToY?(ratio * maxScroll)
                isDraggingThumb = true
                dragGrabOffsetFromThumbTop = geom.thumbH * 0.5
                setHoverExpanded(true)
            } else {
                let pageStep = max(80, (fullViewportHeight - topObscuredInset) * 0.875)
                let nextY = (pt.y < geom.thumbY) ? max(0, scrollY - pageStep) : min(maxScroll, scrollY + pageStep)
                onScrollToY?(nextY)
                flashScroller()
            }
        }
    }

    override func mouseDragged(with event: NSEvent) {
        guard isDraggingThumb, canScroll else { return }
        let pt = convert(event.locationInWindow, from: nil)
        let geom = computeThumbGeometry()
        let travel = max(1.0, geom.usableTrack - geom.thumbH)
        let clampedTop = max(geom.minY, min(geom.maxY - geom.thumbH, pt.y - dragGrabOffsetFromThumbTop))
        let fraction = (clampedTop - geom.minY) / travel
        onScrollToY?(fraction * maxScrollOffset)
    }

    override func mouseUp(with event: NSEvent) {
        guard isDraggingThumb else { return }
        isDraggingThumb = false
        let pt = convert(event.locationInWindow, from: nil)
        let stillInside = bounds.contains(pt)
        if !stillInside {
            setHoverExpanded(false)
            if !prefersAlwaysVisible {
                scheduleAutoHide(delay: 0.55)
            }
        } else {
            updateColors(animated: true)
        }
    }

    // MARK: - Geometry & Styling

    private var prefersAlwaysVisible = NSScroller.preferredScrollerStyle == .legacy

    private var maxScrollOffset: CGFloat {
        max(0, contentHeight - fullViewportHeight)
    }

    private var canScroll: Bool {
        isEligiblePage && pageScale <= 1.02 && maxScrollOffset > 1.5 && bounds.height > 32
    }

    private struct ThumbGeometry {
        let minY: CGFloat
        let maxY: CGFloat
        let usableTrack: CGFloat
        let thumbY: CGFloat
        let thumbH: CGFloat
    }

    private func computeThumbGeometry() -> ThumbGeometry {
        let trackH = max(1.0, bounds.height)
        let minY = Self.verticalEndCapMargin
        let maxY = max(minY + 1.0, trackH - Self.verticalEndCapMargin)
        let usable = max(1.0, maxY - minY)

        let maxScroll = maxScrollOffset
        guard maxScroll > 0.5 else {
            return ThumbGeometry(minY: minY, maxY: maxY, usableTrack: usable, thumbY: minY, thumbH: usable)
        }

        // Rubber-band compression matching NSScrollView / WebKit Scrollbar:
        // overscrollY > 0 means pulling down at top; overscrollY < 0 means pulling up at bottom.
        let stretchMag = abs(overscrollY) * 2.2
        let effectiveTotal = max(fullViewportHeight + 1.0, contentHeight + stretchMag)
        let proportion = max(0.02, min(1.0, fullViewportHeight / effectiveTotal))
        let rawThumbH = usable * proportion
        let thumbH = min(usable * 0.92, max(min(Self.minThumbLength, usable * 0.5), rawThumbH))
        let travel = max(0.0, usable - thumbH)

        let thumbY: CGFloat
        if overscrollY > 0.05 {
            // Top rubber-band: keep top edge pinned strictly at `minY` right below the toolbar!
            thumbY = minY
        } else if overscrollY < -0.05 {
            // Bottom rubber-band: keep bottom edge pinned strictly at `maxY`!
            thumbY = maxY - thumbH
        } else {
            let frac = max(0.0, min(1.0, scrollY / maxScroll))
            thumbY = minY + travel * frac
        }

        return ThumbGeometry(minY: minY, maxY: maxY, usableTrack: usable, thumbY: thumbY, thumbH: thumbH)
    }

    private func layoutScrollerLayers(animatedWidth: Bool) {
        let geom = computeThumbGeometry()
        let expanded = isHoverExpanded || isDraggingThumb || prefersAlwaysVisible
        let thumbW = expanded ? Self.expandedThumbWidth : Self.normalThumbWidth
        let thumbX = bounds.width - Self.trailingMargin - thumbW

        CATransaction.begin()
        if animatedWidth {
            CATransaction.setAnimationDuration(0.14)
            CATransaction.setAnimationTimingFunction(CAMediaTimingFunction(name: .easeOut))
        } else {
            CATransaction.setDisableActions(true)
        }
        let trackRect = NSRect(x: 0, y: 0, width: bounds.width, height: bounds.height)
        if trackLayer.frame != trackRect {
            trackLayer.frame = trackRect
        }
        thumbLayer.frame = NSRect(x: thumbX, y: geom.thumbY, width: thumbW, height: geom.thumbH)
        if thumbLayer.cornerRadius != thumbW * 0.5 { thumbLayer.cornerRadius = thumbW * 0.5 }
        CATransaction.commit()
    }

    private func setHoverExpanded(_ expanded: Bool) {
        guard expanded != isHoverExpanded else { return }
        isHoverExpanded = expanded
        layoutScrollerLayers(animatedWidth: true)
        updateColors(animated: true)
    }

    private func cancelAutoHide() {
        autoHideArmed = false
        lastAutoHideScheduleAt = 0
        autoHideTimer?.schedule(deadline: .distantFuture)
    }

    private func showScroller() {
        let showTrack = isHoverExpanded || isDraggingThumb || prefersAlwaysVisible
        let targetTrackOpacity: Float = showTrack ? 1.0 : 0.0
        if isVisibleState && thumbLayer.opacity > 0.99 && abs(trackLayer.opacity - targetTrackOpacity) < 0.01 {
            return
        }
        isVisibleState = true
        CATransaction.begin()
        CATransaction.setAnimationDuration(0.10)
        thumbLayer.opacity = 1.0
        trackLayer.opacity = targetTrackOpacity
        CATransaction.commit()
    }

    private func scheduleAutoHide(delay: TimeInterval = 0.78) {
        guard !prefersAlwaysVisible, !isHoverExpanded, !isDraggingThumb else { return }
        let now = CACurrentMediaTime()
        if autoHideArmed, let timer = autoHideTimer {
            if (now - lastAutoHideScheduleAt) < 0.08 {
                return
            }
            lastAutoHideScheduleAt = now
            timer.schedule(deadline: .now() + delay, leeway: .milliseconds(30))
            return
        }
        autoHideArmed = true
        lastAutoHideScheduleAt = now
        if let timer = autoHideTimer {
            timer.schedule(deadline: .now() + delay, leeway: .milliseconds(30))
            return
        }
        let timer = DispatchSource.makeTimerSource(queue: .main)
        timer.setEventHandler { [weak self] in
            guard let self, self.autoHideArmed else { return }
            self.autoHideArmed = false
            guard !self.isHoverExpanded, !self.isDraggingThumb, !self.prefersAlwaysVisible else { return }
            self.isVisibleState = false
            CATransaction.begin()
            CATransaction.setAnimationDuration(0.24)
            CATransaction.setAnimationTimingFunction(CAMediaTimingFunction(name: .easeInEaseOut))
            self.thumbLayer.opacity = 0.0
            self.trackLayer.opacity = 0.0
            CATransaction.commit()
        }
        timer.schedule(deadline: .now() + delay, leeway: .milliseconds(30))
        timer.resume()
        autoHideTimer = timer
    }

    private func refreshVisibilityForPreferredStyle() {
        layoutScrollerLayers(animatedWidth: false)
        updateColors(animated: false)
        if !canScroll {
            if isVisibleState || isDraggingThumb || isHoverExpanded { hideImmediately() }
        } else if prefersAlwaysVisible {
            cancelAutoHide()
            showScroller()
        } else if isVisibleState {
            scheduleAutoHide()
        }
    }

    private func updateColors(animated: Bool) {
        let active = isHoverExpanded || isDraggingThumb
        let knobFill: NSColor
        let knobBorder: NSColor
        let slotFill: NSColor

        if isDarkSurface {
            knobFill = NSColor(calibratedWhite: 1.0, alpha: isDraggingThumb ? 0.72 : (active ? 0.62 : 0.48))
            knobBorder = NSColor(calibratedWhite: 0.0, alpha: 0.28)
            slotFill = NSColor(calibratedWhite: 0.12, alpha: prefersAlwaysVisible ? 0.72 : 0.46)
        } else {
            knobFill = NSColor(calibratedWhite: 0.0, alpha: isDraggingThumb ? 0.68 : (active ? 0.58 : 0.45))
            knobBorder = NSColor(calibratedWhite: 1.0, alpha: 0.34)
            slotFill = NSColor(calibratedWhite: 0.96, alpha: prefersAlwaysVisible ? 0.78 : 0.54)
        }

        let showTrack = isVisibleState && (active || prefersAlwaysVisible)
        CATransaction.begin()
        if animated {
            CATransaction.setAnimationDuration(0.12)
        } else {
            CATransaction.setDisableActions(true)
        }
        thumbLayer.backgroundColor = knobFill.cgColor
        thumbLayer.borderColor = knobBorder.cgColor
        trackLayer.backgroundColor = slotFill.cgColor
        if isVisibleState {
            trackLayer.opacity = showTrack ? 1.0 : 0.0
        }
        CATransaction.commit()
    }
}
