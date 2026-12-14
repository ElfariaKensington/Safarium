import AppKit
import QuartzCore

/// Presentation model passed from `SafariWindowController` into `CompactTabAddressBar` & `SafariSidebarView`.
struct TabPresentationItem {
    let id: String
    let title: String
    let url: URL?
    let favicon: NSImage?
    let isLoading: Bool
    let progress: Double
    let isActive: Bool
    let isPinned: Bool
    let audio: TabAudioState
    let isSelected: Bool

    init(id: String, title: String, url: URL?, favicon: NSImage?, isLoading: Bool, progress: Double, isActive: Bool, isPinned: Bool = false,
         audio: TabAudioState = .none, isSelected: Bool = false) {
        self.id = id
        self.title = title
        self.url = url
        self.favicon = favicon
        self.isLoading = isLoading
        self.progress = progress
        self.isActive = isActive
        self.isPinned = isPinned
        self.audio = audio
        self.isSelected = isSelected
    }
}

/// A tab's sound indicator, like Safari's: shown while the page plays sound, and while the tab is muted.
enum TabAudioState: Equatable {
    case none, playing, muted

    var symbolName: String { self == .muted ? "speaker.slash.fill" : "speaker.wave.2.fill" }
    var toolTip: String { self == .muted ? "Unmute This Tab" : "Mute This Tab" }
}

/// 1:1 port of Safarium's `SafariumCompactTrackHostView` + `SafariumTabItemView` + `SafariumFocusRingOverlayView`
/// (`SafariumTabBarView.swift:703–1528`, `SafariumUnifiedField.swift:738–783`):
/// - **Exact Safarium Sizing & Positioning**:
///   - Continuous `36 pt` (`r = 18 pt`) outer stadium track centered cleanly between left & right toolbar capsules
///   - Natural tab width = `310 pt` (`1 tab = 310 pt`, `2 tabs = 620 pt`, `N tabs = min(avail, N * 310 pt)`)
///   - Equal tab widths across all tabs (active pill keeps `min(maxActive, max(equal, 200))` only when crowded)
///   - **NEVER expands or shifts on URL focus or active-tab click**
/// - **Exact Safarium Animations**:
///   - Tab open/close & sidebar toggle: `0.28 s` `CAMediaTimingFunction(controlPoints: 0.25, 0.1, 0.25, 1.0)`
///     for both track width (`widthConstraint.animator()`) and individual slot frames (`v.animator().frame`)
///   - Newly opened tab expands smoothly from width `0 -> slotW` & `alpha 0 -> 1`
///   - Closed tab fades out cleanly over `0.18 s` before removal
///   - Plain tab switch: instant crisp frame swap (zero laggy slide, matching native macOS 27 Safari)
///   - Track tint color crossfade: `0.22 s` `.easeInEaseOut`
///   - Focus blue halo contraction: `0.20 s` (`inset(-5.5, -4.5) -> tight`, `lineWidth 4.2 -> 2.75`, `opacity 0 -> 1`)
///     and `0.08 s` `.easeOut` vanish on unfocus, completely unclipped above the track
///   - Asymmetric icon/URL focus glide: `0.19 s` in / `0.28 s` out (`controlPoints(0.2, 0.9, 0.3, 1.0)`)
///   - Live horizontal drag-to-reorder tabs inside the compact track with `0.28 s` sibling swaps
final class CompactTabAddressBar: NSView, NSTextFieldDelegate, NSGestureRecognizerDelegate, NSSpringLoadingDestination {
    var onSelectTab: ((String) -> Void)?
    /// Fired on Cmd-click or Shift-click on a tab to toggle/extend multiple tab selection.
    var onModifyTabSelection: ((String, NSEvent.ModifierFlags) -> Void)?
    var onCloseTab: ((String) -> Void)?
    var onTabHoverChanged: ((String, NSView, Bool) -> Void)?
    var onReorderTabs: (([String]) -> Void)?
    var canTearOffSingleTab: (() -> Bool)?
    /// Fired when a tab is dragged past the tab bar boundary: `(tabID, pillRectInScreen, cursorOffsetInPill, mouseScreen)`.
    var onBeginTabTearOff: ((String, NSRect, NSPoint, NSPoint) -> Void)?
    var onSubmitURLString: ((String) -> Void)?
    var onReloadOrStop: (() -> Void)?
    var onShowPageMenu: ((NSButton) -> Void)?
    /// The speaker in the active pill or on an inactive tab was clicked: toggle that tab's mute.
    var onToggleTabMute: ((String) -> Void)?
    var onDistractionControlCancel: (() -> Void)?
    var onDistractionControlDone: (() -> Void)?
    var onAddressFocusChanged: ((Bool) -> Void)?
    var onAddressQueryChanged: ((String) -> Void)?
    var onActivePillLayoutChanged: (() -> Void)?
    var onMoveSelection: ((Int) -> Void)?
    var onCommitSelectedSuggestion: (() -> Bool)?
    /// Exact Safari 2-stage Esc: if the Address Bar Popover is visible, first Esc dismisses ONLY the popover
    /// while keeping the address field focused; second Esc ends address editing. Returns `true` if consumed.
    var onDismissPopoverOnly: (() -> Bool)?
    /// Fired when a URL or file is dropped onto the tab/address bar: `(url, targetTabID, openInNewTab)`.
    var onDropURL: ((URL, String?, Bool) -> Void)?

    /// Enables exact macOS 27 Safari Private Browsing active-pill styling (dark charcoal `#5B5B5E` active pill
    /// with crisp white text/icons while keeping the surrounding tab track & inactive tabs light/theme-adaptive).
    var isPrivateMode: Bool = false {
        didSet {
            guard isPrivateMode != oldValue else { return }
            applyAppearanceToSubviews(animated: false)
        }
    }

    /// Tracks whether the hosting window is active (key/main). On macOS 27 Tahoe, tinted `NSGlassEffectView`
    /// dims to dark gray when unfocused; keeping `tintColor = nil` + light fill preserves Safari's elevated pill look.
    private(set) var isWindowFocused: Bool = true

    func setWindowFocused(_ focused: Bool) {
        guard isWindowFocused != focused else { return }
        isWindowFocused = focused
        applyAppearanceToSubviews(animated: false)
    }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        syncWindowFocusStateIfVisible()
    }

    override func viewWillDraw() {
        super.viewWillDraw()
        syncWindowFocusStateIfVisible()
    }

    private func syncWindowFocusStateIfVisible() {
        guard let win = window, win.isVisible else { return }
        let focused = win.isMainWindow || win.isKeyWindow
        if focused != isWindowFocused {
            setWindowFocused(focused)
        }
    }

    var activePillAnchorView: NSView { activePillSurfaceView }
    var isAddressBarEditing: Bool { isEditingAddress }
    var isTabDragActive: Bool { compactDraggingTabId != nil || SafariTabDragCoordinator.shared.isDragging }

    override var mouseDownCanMoveWindow: Bool { false }

    /// Returns true when `ptInWindow` falls inside the visible tab track (active or inactive tabs).
    func isPointInTabTrack(_ ptInWindow: NSPoint) -> Bool {
        let ptInHost = trackHostView.convert(ptInWindow, from: nil)
        return trackHostView.bounds.contains(ptInHost)
    }

    /// Hit-tests a window point against both the active tab pill and every inactive tab slot (for middle-click-to-close).
    func tabID(atWindowPoint ptInWindow: NSPoint) -> String? {
        guard !items.isEmpty else { return nil }
        let ptInHost = trackHostView.convert(ptInWindow, from: nil)
        guard trackHostView.bounds.contains(ptInHost) else { return nil }
        if activePillSurfaceView.frame.contains(ptInHost), !activeTabID.isEmpty {
            return activeTabID
        }
        for v in inactiveTabViews {
            if v.frame.contains(ptInHost) {
                return v.tabID
            }
        }
        return nil
    }

    var isSidebarOpen: Bool = false {
        didSet {
            guard oldValue != isSidebarOpen else { return }
            rebuildAndLayout()
        }
    }

    override var isFlipped: Bool { true }

    // Outer centered track host (36pt tall, dynamic width min(avail, N * 290pt); frame-positioned for synchronized 120Hz animations)
    private let trackHostView = FlippedTrackHostView()
    private var currentTrackTargetWidth: CGFloat = SafariMetrics.activePillSingleTabWidth

    private let trackBgView = PassthroughTrackView()
    private var trackGlassView: AdaptiveGlassSurfaceView?
    private let activePillSurfaceView = FlippedActivePillView()
    private let activePillGlassHost = PassthroughTrackView()
    private var activePillGlassView: AdaptiveGlassSurfaceView?
    private var lastAppliedControlsInk: Bool?
    private var lastAppliedControlsPlaceholderState: Bool?
    private var lastAppliedControlsDoneEnabled: Bool?
    private let activePillSDROutlineView = PassthroughSDROutlineView(cornerRadius: SafariMetrics.tabInnerCornerRadius)
    private let activePillHoverTintView = PassthroughTrackView()
    private let hdrHighlightView = HDRPillHighlightView()
    private let activeCloseButton = CompactTabCloseButton()
    private let centeredTitleClipView = PassthroughTrackView()
    private let centeredTitleStack = NSStackView()
    private let centeredFaviconBadge = NSView()
    private let centeredFaviconView = NSImageView()
    private let activeDisplayLabel = NSTextField(labelWithString: "")
    private let editingIconView = NSImageView()
    private let addressTextField = NSTextField()
    private let hoverReloadButton = HoverablePillIconButton()
    private let pageMenuButton = HoverablePillIconButton()
    private let distractionBadgeButton = HoverablePillIconButton()
    private let audioButton = HoverablePillIconButton()
    private var activeAudioState: TabAudioState = .none {
        didSet { if oldValue != activeAudioState { updateActiveHoverControls() } }
    }
    private var compactAudioTrailingConstraint: NSLayoutConstraint?
    private var standaloneAudioLeadingConstraint: NSLayoutConstraint?
    private let distractionOverlayView = NSView()
    private let distractionIconView = NSImageView()
    private let distractionStatusLabel = NSTextField(labelWithString: "Click an item to hide")
    private let distractionCancelButton = HoverablePillIconButton()
    private let distractionDoneButton = HoverablePillIconButton()
    private(set) var isDistractionControlActive: Bool = false
    private(set) var distractionHiddenSessionCount: Int = 0
    private(set) var hiddenDistractingItemsCount: Int = 0
    private var compactBadgeTrailingConstraint: NSLayoutConstraint?
    private var standaloneBadgeLeadingConstraint: NSLayoutConstraint?
    private let progressBarHostView = PassthroughTrackView()
    private let progressBarLayer = CALayer()
    private var displayedProgress: Double = 0.0
    private var lastRawProgress: Double = 0.0
    private var wasProgressLoading: Bool = false
    private var progressTabID: String = ""
    private var progressURLString: String = ""
    private var lastProgressBarWidth: CGFloat = 0.0
    private var progressFadeWorkItem: DispatchWorkItem?
    private var progressShowWorkItem: DispatchWorkItem?
    private var isShowingLoadingUI: Bool = false
    private var pendingImmediateLoadingTabID: String?
    private var progressTrickleTimer: Timer?
    private let focusRingOverlay = SafariFocusRingOverlayView()

    private var inactiveTabViews: [CompactInactiveTabView] = []
    private weak var activeClosingGhostView: CompactInactiveTabView?
    private var separatorViewsByKey: [String: NSView] = [:]
    private var transientSeparatorViews: [NSView] = []
    private var tabSwitchTransitionToken: Int = 0
    private var transientTabSwitchViews: [NSView] = []
    private var isTabSwitchContentCrossfading: Bool = false
    private var pendingTabSwitchPlan: TabSwitchAnimationPlan?
    private var activePillTrackingArea: NSTrackingArea?
    private var isActivePillHovered = false

    private var items: [TabPresentationItem] = []
    private var theme: AdaptiveChromeTheme = .defaultLight
    private var isEditingAddress = false
    private var lastUserTypedQuery: String = ""
    private var isApplyingInlineCompletion: Bool = false
    private var suppressAutoInlineCompletion: Bool = false
    private var isFocusingAddressBar = false
    private var activeTabID: String = ""
    private var activeURLString: String = ""
    private var activeIsLoading: Bool = false
    private var activeIsStartPage: Bool = false
    private var activeFavicon: NSImage?
    private var centeredTitleLeadingConstraint: NSLayoutConstraint?
    private var centeredTitleTrailingConstraint: NSLayoutConstraint?
    private var centeredTitleClipLeadingConstraint: NSLayoutConstraint?
    private var centeredTitleClipTrailingConstraint: NSLayoutConstraint?
    private var addressTextFieldLeadingConstraint: NSLayoutConstraint?
    private var addressTextFieldTrailingConstraint: NSLayoutConstraint?
    private var editingIconLeadingConstraint: NSLayoutConstraint?
    private var compactPageMenuTrailingConstraint: NSLayoutConstraint?
    private var compactReloadTrailingConstraint: NSLayoutConstraint?
    private var standalonePageMenuLeadingConstraint: NSLayoutConstraint?
    private var standaloneReloadTrailingConstraint: NSLayoutConstraint?

    /// Safari hover-locked tab close state (`06_close_inactive.png`): when closing a tab via its mouse `×` button,
    /// keep remaining tab widths frozen until the pointer leaves the tab bar so the next `×` slides under the cursor.
    private var hoverLockedRegularSlotWidth: CGFloat?
    private var hoverLockedActiveSlotWidth: CGFloat?
    private var hoverLockedTrackMinX: CGFloat?
    private var pendingMouseCloseLock: Bool = false

    private var hasLaidOutOnce = false
    private var lastLayoutFrame: NSRect = .zero
    private var externalAnimationCount: Int = 0
    var suppressNextBoundsLayout: Bool = false
    /// Set by the toolbar right before it animates a width change of this bar (back/forward capsule pop in/out), so
    /// the next layout animates the track and slots with the same timing instead of snapping.
    private var pendingWidthAnimation: (duration: TimeInterval, timingFunction: CAMediaTimingFunction?)?
    private var lastStructureSig: String = ""
    private var lastAnimatedSlotCount: Int = 0
    private var lastActiveTabID: String = ""
    private var lastTrackBgColor: CGColor?
    private var lastActiveTargetFrame: NSRect = .zero
    private var lastReportedPillRectInWindow: NSRect = .zero
    private var pendingActiveStartFrame: NSRect?
    private var pendingActiveFadeInSlide: Bool = false

    /// Ref-counted deferral so the blue focus ring never floats ahead of concurrent tab/track/sidebar animations.
    private var activeLayoutAnimationCount: Int = 0
    private var pendingAnimatedFocusRing: Bool = false
    private var isDeferringFocusRing: Bool {
        activeLayoutAnimationCount > 0 || compactDraggingTabId != nil
    }

    // Compact drag-to-reorder & cross-window tear-off state (Safarium 1:1)
    private var compactDraggingTabId: String?
    private var compactDragStartX: CGFloat = 0
    private var compactDragStartOriginX: CGFloat = 0
    private var activeDragOriginInWindow: NSPoint?
    private var hiddenDraggedTabID: String?
    var externalDropPlaceholder: (tabID: String, index: Int)?
    var lastExternalPlaceholderSlotRectInTrack: NSRect = .zero

    /// When `true` (Separate or Vertical tab layout), renders only the active tab's address pill
    /// inside the top toolbar while the tab list lives in the Separate tab strip or Vertical sidebar.
    var singleAddressOnlyMode: Bool = false {
        didSet {
            guard singleAddressOnlyMode != oldValue else { return }
            updateActiveHoverControls()
            rebuildAndLayout(forceAnimated: true)
        }
    }

    /// When `true` (Tab Overview is presented), keeps all tabs in their exact slots in the tab bar
    /// while switching only the active tab pill to Safari's empty "Search or enter website name" prompt.
    var isTabOverviewActive: Bool = false {
        didSet {
            guard isTabOverviewActive != oldValue else { return }
            if isEditingAddress {
                endAddressEditing(restoreURL: true)
            }
            applyOverviewPresentationState()
            updateActiveHoverControls()
        }
    }

    var isCurrentlyEditingAddress: Bool { isEditingAddress }

    var displayedItems: [TabPresentationItem] {
        var base = items
        if let hiddenID = hiddenDraggedTabID {
            base = base.filter { $0.id != hiddenID }
        }
        if (singleAddressOnlyMode || isDistractionControlActive), let active = base.first(where: { $0.isActive }) {
            return [active]
        }
        return base
    }

    var distractionStatusText: String {
        distractionStatusLabel.stringValue
    }

    var isDistractionBadgeVisible: Bool {
        !distractionBadgeButton.isHidden
    }

    func setDistractionControlMode(active: Bool, sessionHiddenCount: Int = 0) {
        let stateChanged = (isDistractionControlActive != active)
        isDistractionControlActive = active
        distractionHiddenSessionCount = max(0, sessionHiddenCount)
        if distractionHiddenSessionCount == 0 {
            distractionStatusLabel.stringValue = "Click an item to hide"
        } else if distractionHiddenSessionCount == 1 {
            distractionStatusLabel.stringValue = "1 item hidden"
        } else {
            distractionStatusLabel.stringValue = "\(distractionHiddenSessionCount) items hidden"
        }
        if active && isEditingAddress {
            endAddressEditing(restoreURL: true)
        }
        distractionDoneButton.isEnabled = distractionHiddenSessionCount > 0
        if stateChanged {
            rebuildAndLayout(forceAnimated: true)
        }
        updateActiveHoverControls()
        applyAppearanceToSubviews(animated: stateChanged)
    }

    func setHiddenDistractingItemsCount(_ count: Int) {
        let clamped = max(0, count)
        guard hiddenDistractingItemsCount != clamped else { return }
        hiddenDistractingItemsCount = clamped
        distractionBadgeButton.toolTip = clamped == 1
            ? "1 Hidden Distracting Item"
            : "\(clamped) Hidden Distracting Items"
        updateActiveHoverControls()
    }

    private func applyOverviewPresentationState() {
        cancelTabSwitchOverlays(restoreActiveContent: true)
        if isTabOverviewActive {
            activeDisplayLabel.stringValue = "Search or enter website name"
            activeDisplayLabel.lineBreakMode = .byTruncatingTail
            centeredFaviconView.image = AssetLoader.shared.symbol(
                named: "magnifyingglass",
                pointSize: 13.5,
                weight: .medium
            )
            centeredFaviconView.contentTintColor = placeholderSecondaryInk()
            centeredFaviconBadge.layer?.backgroundColor = NSColor.clear.cgColor
            if !isEditingAddress {
                addressTextField.stringValue = ""
            }
            updateProgress(1.0, isLoading: false, urlString: "", tabID: activeTabID)
            applyAppearanceToSubviews(animated: false)
        } else {
            update(items: items, animated: false)
        }
    }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        setupHierarchy()
        registerForDraggedTypes([.URL, .fileURL, .string, .tiff, .png])
    }

    private var springLoadTargetTabID: String?

    private func inactiveTabSlot(atWindowPoint locationInWindow: NSPoint) -> CompactInactiveTabView? {
        let ptInHost = trackHostView.convert(locationInWindow, from: nil)
        return inactiveTabViews.first(where: { !$0.isHidden && $0.tabID != activeTabID && $0.frame.contains(ptInHost) })
    }

    private func clearSpringLoadState() {
        springLoadTargetTabID = nil
        for v in inactiveTabViews {
            v.setSpringLoadHighlight(.none)
        }
    }

    private func updateSpringLoadTarget(for sender: NSDraggingInfo) -> NSSpringLoadingOptions {
        guard let hit = inactiveTabSlot(atWindowPoint: sender.draggingLocation) else {
            clearSpringLoadState()
            return []
        }
        if springLoadTargetTabID != hit.tabID {
            for v in inactiveTabViews where v.tabID != hit.tabID {
                v.setSpringLoadHighlight(.none)
            }
            springLoadTargetTabID = hit.tabID
        }
        return .enabled
    }

    static func extractDroppedURL(from pasteboard: NSPasteboard) -> URL? {
        if let urls = pasteboard.readObjects(forClasses: [NSURL.self], options: nil) as? [URL],
           let first = urls.first,
           let scheme = first.scheme?.lowercased(),
           ["http", "https", "file", "safarium", "chrome", "view-source"].contains(scheme) {
            return first
        }
        if let str = pasteboard.string(forType: .string)?.trimmingCharacters(in: .whitespacesAndNewlines),
           !str.isEmpty {
            if let u = URL(string: str), let s = u.scheme?.lowercased(),
               ["http", "https", "file", "safarium", "chrome", "view-source"].contains(s) {
                return u
            }
            if str.contains(".") && !str.contains(" ") && !str.contains("://") {
                return URL(string: "https://\(str)")
            }
        }
        return nil
    }

    override func draggingEntered(_ sender: NSDraggingInfo) -> NSDragOperation {
        if Self.extractDroppedURL(from: sender.draggingPasteboard) != nil { return .copy }
        return inactiveTabSlot(atWindowPoint: sender.draggingLocation) != nil ? .generic : []
    }

    override func draggingUpdated(_ sender: NSDraggingInfo) -> NSDragOperation {
        if Self.extractDroppedURL(from: sender.draggingPasteboard) != nil { return .copy }
        return inactiveTabSlot(atWindowPoint: sender.draggingLocation) != nil ? .generic : []
    }

    override func draggingExited(_ sender: NSDraggingInfo?) {
        clearSpringLoadState()
    }

    override func draggingEnded(_ sender: NSDraggingInfo) {
        clearSpringLoadState()
    }

    func springLoadingEntered(_ draggingInfo: NSDraggingInfo) -> NSSpringLoadingOptions {
        updateSpringLoadTarget(for: draggingInfo)
    }

    func springLoadingUpdated(_ draggingInfo: NSDraggingInfo) -> NSSpringLoadingOptions {
        updateSpringLoadTarget(for: draggingInfo)
    }

    func springLoadingHighlightChanged(_ draggingInfo: NSDraggingInfo) {
        let highlight = draggingInfo.springLoadingHighlight
        guard let targetID = springLoadTargetTabID else {
            clearSpringLoadState()
            return
        }
        for v in inactiveTabViews {
            v.setSpringLoadHighlight(v.tabID == targetID ? highlight : .none)
        }
    }

    func springLoadingActivated(_ activated: Bool, draggingInfo: NSDraggingInfo) {
        let targetID = springLoadTargetTabID
        clearSpringLoadState()
        guard activated, let targetID, targetID != activeTabID else { return }
        onSelectTab?(targetID)
    }

    func springLoadingExited(_ draggingInfo: NSDraggingInfo) {
        clearSpringLoadState()
    }

    override func performDragOperation(_ sender: NSDraggingInfo) -> Bool {
        clearSpringLoadState()
        guard let url = Self.extractDroppedURL(from: sender.draggingPasteboard) else { return false }
        let ptInHost = trackHostView.convert(sender.draggingLocation, from: nil)
        let cmdHeld = NSEvent.modifierFlags.contains(.command)

        var targetTabID: String?
        if activePillSurfaceView.frame.contains(ptInHost), !activeTabID.isEmpty {
            targetTabID = activeTabID
        } else if let hitInactive = inactiveTabViews.first(where: { !$0.isHidden && $0.frame.contains(ptInHost) }) {
            targetTabID = hitInactive.tabID
        } else if trackHostView.bounds.contains(ptInHost) {
            // Dropped on a 1–2 pt gap/border inside the tab track: pick the nearest tab slot horizontally.
            var candidates: [(id: String, midX: CGFloat)] = []
            if !activeTabID.isEmpty {
                candidates.append((activeTabID, activePillSurfaceView.frame.midX))
            }
            for v in inactiveTabViews where !v.isHidden {
                candidates.append((v.tabID, v.frame.midX))
            }
            targetTabID = candidates.min(by: { abs($0.midX - ptInHost.x) < abs($1.midX - ptInHost.x) })?.id
        }

        let openInNewTab = cmdHeld || (targetTabID == nil)
        onDropURL?(url, targetTabID, openInNewTab)
        return true
    }

    deinit {
        progressTrickleTimer?.invalidate()
        progressTrickleTimer = nil
        progressFadeWorkItem?.cancel()
        progressFadeWorkItem = nil
        progressShowWorkItem?.cancel()
        progressShowWorkItem = nil
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    private func setupHierarchy() {
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.masksToBounds = false

        // Frame-positioned inside CompactTabAddressBar so open/close/resize animations run in ONE
        // synchronized Core Animation transaction with slot frames (zero Auto Layout constraint lag/snap).
        trackHostView.translatesAutoresizingMaskIntoConstraints = true
        trackHostView.frame = NSRect(x: 0, y: 0, width: SafariMetrics.activePillSingleTabWidth, height: SafariMetrics.tabPillHeight)
        trackHostView.wantsLayer = true
        trackHostView.layer?.masksToBounds = false
        addSubview(trackHostView)
        heightAnchor.constraint(equalToConstant: SafariMetrics.tabPillHeight).isActive = true

        // Continuous 36pt recessed translucent stadium track groove (soft recessed fill, zero harsh border)
        trackBgView.frame = trackHostView.bounds
        trackBgView.wantsLayer = true
        trackBgView.layer?.cornerRadius = SafariMetrics.tabPillCornerRadius
        trackBgView.layer?.cornerCurve = .continuous
        trackBgView.layer?.masksToBounds = true
        trackBgView.layer?.borderWidth = 0.0
        if #available(macOS 26.0, *) {
            let tgv = AdaptiveGlassSurfaceView(
                cornerRadius: SafariMetrics.tabPillCornerRadius,
                interactive: false
            )
            tgv.isHidden = !BrowserSettings.shared.refractiveGlassToolbar
            trackBgView.addSubview(tgv)
            NSLayoutConstraint.activate([
                tgv.leadingAnchor.constraint(equalTo: trackBgView.leadingAnchor),
                tgv.trailingAnchor.constraint(equalTo: trackBgView.trailingAnchor),
                tgv.topAnchor.constraint(equalTo: trackBgView.topAnchor),
                tgv.bottomAnchor.constraint(equalTo: trackBgView.bottomAnchor)
            ])
            self.trackGlassView = tgv
        }
        trackHostView.addSubview(trackBgView)

        // Recessed 31pt active pill (`2.5 pt` inset, `15.5 pt` corner radius) positioned via manual frame (Safarium 1:1)
        setupActivePill()
        trackHostView.addSubview(activePillSurfaceView)

        // Unclipped focus ring overlay sitting above active pill (exact SafariumFocusRingOverlayView)
        focusRingOverlay.frame = trackHostView.bounds
        focusRingOverlay.autoresizingMask = [.width, .height]
        focusRingOverlay.layer?.zPosition = 50
        trackHostView.addSubview(focusRingOverlay, positioned: .above, relativeTo: activePillSurfaceView)
    }

    private func setupActivePill() {
        activePillSurfaceView.frame = NSRect(x: 0, y: 0, width: SafariMetrics.activePillSingleTabWidth, height: SafariMetrics.tabPillHeight)
        activePillSurfaceView.wantsLayer = true
        activePillSurfaceView.layer?.cornerRadius = SafariMetrics.tabInnerCornerRadius
        activePillSurfaceView.layer?.cornerCurve = .continuous
        activePillSurfaceView.layer?.masksToBounds = false
        activePillSurfaceView.layer?.backgroundColor = NSColor.clear.cgColor
        activePillSurfaceView.layer?.zPosition = 10
        if #available(macOS 26.0, *) {
            activePillSurfaceView.layer?.preferredDynamicRange = BrowserSettings.shared.isToolbarGlassHDRDisabled ? .standard : .constrainedHigh
        }

        // Native macOS 27 Liquid Glass surface (smooth native glass edge, zero painted fake border)
        activePillGlassHost.translatesAutoresizingMaskIntoConstraints = false
        activePillGlassHost.wantsLayer = true
        activePillGlassHost.layer?.masksToBounds = false
        activePillSurfaceView.addSubview(activePillGlassHost)
        NSLayoutConstraint.activate([
            activePillGlassHost.leadingAnchor.constraint(equalTo: activePillSurfaceView.leadingAnchor),
            activePillGlassHost.trailingAnchor.constraint(equalTo: activePillSurfaceView.trailingAnchor),
            activePillGlassHost.topAnchor.constraint(equalTo: activePillSurfaceView.topAnchor),
            activePillGlassHost.bottomAnchor.constraint(equalTo: activePillSurfaceView.bottomAnchor)
        ])

        if #available(macOS 26.0, *) {
            let gv = AdaptiveGlassSurfaceView(
                cornerRadius: SafariMetrics.tabInnerCornerRadius,
                interactive: false
            )
            activePillGlassHost.addSubview(gv)
            NSLayoutConstraint.activate([
                gv.leadingAnchor.constraint(equalTo: activePillGlassHost.leadingAnchor),
                gv.trailingAnchor.constraint(equalTo: activePillGlassHost.trailingAnchor),
                gv.topAnchor.constraint(equalTo: activePillGlassHost.topAnchor),
                gv.bottomAnchor.constraint(equalTo: activePillGlassHost.bottomAnchor)
            ])
            self.activePillGlassView = gv
        }

        // Crisp capsule rim drawn ABOVE NSGlassEffectView via Auto Layout so it animates in GPU lockstep.
        activePillSurfaceView.addSubview(activePillSDROutlineView, positioned: .above, relativeTo: activePillGlassHost)
        NSLayoutConstraint.activate([
            activePillSDROutlineView.leadingAnchor.constraint(equalTo: activePillSurfaceView.leadingAnchor),
            activePillSDROutlineView.trailingAnchor.constraint(equalTo: activePillSurfaceView.trailingAnchor),
            activePillSDROutlineView.topAnchor.constraint(equalTo: activePillSurfaceView.topAnchor),
            activePillSDROutlineView.bottomAnchor.constraint(equalTo: activePillSurfaceView.bottomAnchor)
        ])

        // Instant interior hover tint overlay (zero transition animation)
        activePillHoverTintView.translatesAutoresizingMaskIntoConstraints = false
        activePillHoverTintView.wantsLayer = true
        activePillHoverTintView.layer?.cornerRadius = SafariMetrics.tabInnerCornerRadius
        activePillHoverTintView.layer?.cornerCurve = .continuous
        activePillHoverTintView.layer?.masksToBounds = true
        activePillHoverTintView.alphaValue = 0.0
        activePillSurfaceView.addSubview(activePillHoverTintView)
        NSLayoutConstraint.activate([
            activePillHoverTintView.leadingAnchor.constraint(equalTo: activePillSurfaceView.leadingAnchor, constant: 1.0),
            activePillHoverTintView.trailingAnchor.constraint(equalTo: activePillSurfaceView.trailingAnchor, constant: -1.0),
            activePillHoverTintView.topAnchor.constraint(equalTo: activePillSurfaceView.topAnchor, constant: 1.0),
            activePillHoverTintView.bottomAnchor.constraint(equalTo: activePillSurfaceView.bottomAnchor, constant: -1.0)
        ])

        // Handle active pill click (focus) vs tab drag (never moves window!)
        activePillSurfaceView.onMouseDown = { [weak self] event in
            self?.handleActivePillMouseDown(event)
        }
        activePillSurfaceView.interactiveControlsProvider = { [weak self] in
            guard let self else { return [] }
            if self.isDistractionControlActive {
                return [self.distractionOverlayView]
            }
            var controls: [NSView] = [self.activeCloseButton, self.hoverReloadButton, self.distractionBadgeButton, self.audioButton, self.pageMenuButton]
            if self.isEditingAddress {
                controls.append(self.addressTextField)
            }
            return controls
        }

        hdrHighlightView.translatesAutoresizingMaskIntoConstraints = false
        hdrHighlightView.cornerRadius = SafariMetrics.tabInnerCornerRadius
        activePillSurfaceView.addSubview(hdrHighlightView)
        NSLayoutConstraint.activate([
            hdrHighlightView.leadingAnchor.constraint(equalTo: activePillSurfaceView.leadingAnchor),
            hdrHighlightView.trailingAnchor.constraint(equalTo: activePillSurfaceView.trailingAnchor),
            hdrHighlightView.topAnchor.constraint(equalTo: activePillSurfaceView.topAnchor),
            hdrHighlightView.bottomAnchor.constraint(equalTo: activePillSurfaceView.bottomAnchor)
        ])

        // Clean `12.5 pt` dark-circle `xmark` close button on LEFT (exact Safarium compact close glyph)
        activeCloseButton.translatesAutoresizingMaskIntoConstraints = false
        activeCloseButton.wantsLayer = true
        activeCloseButton.onClick = { [weak self] in
            self?.activeCloseClicked()
        }
        activeCloseButton.isHidden = true
        activePillSurfaceView.addSubview(activeCloseButton)

        // Centered favicon + domain stack
        centeredTitleStack.orientation = .horizontal
        centeredTitleStack.alignment = .centerY
        centeredTitleStack.spacing = 6.0
        centeredTitleStack.translatesAutoresizingMaskIntoConstraints = false
        centeredTitleStack.wantsLayer = true

        centeredFaviconBadge.translatesAutoresizingMaskIntoConstraints = false
        centeredFaviconBadge.wantsLayer = true
        centeredFaviconBadge.layer?.cornerRadius = 3.0
        centeredFaviconBadge.layer?.masksToBounds = false
        NSLayoutConstraint.activate([
            centeredFaviconBadge.widthAnchor.constraint(equalToConstant: SafariMetrics.fieldIconSize),
            centeredFaviconBadge.heightAnchor.constraint(equalToConstant: SafariMetrics.fieldIconSize)
        ])

        centeredFaviconView.translatesAutoresizingMaskIntoConstraints = false
        centeredFaviconView.imageScaling = .scaleProportionallyDown
        centeredFaviconBadge.addSubview(centeredFaviconView)
        NSLayoutConstraint.activate([
            centeredFaviconView.centerXAnchor.constraint(equalTo: centeredFaviconBadge.centerXAnchor),
            centeredFaviconView.centerYAnchor.constraint(equalTo: centeredFaviconBadge.centerYAnchor),
            centeredFaviconView.widthAnchor.constraint(equalToConstant: SafariMetrics.fieldIconSize),
            centeredFaviconView.heightAnchor.constraint(equalToConstant: SafariMetrics.fieldIconSize)
        ])

        activeDisplayLabel.font = NSFont.systemFont(ofSize: 13.0, weight: .regular)
        activeDisplayLabel.lineBreakMode = .byTruncatingMiddle
        activeDisplayLabel.maximumNumberOfLines = 1
        activeDisplayLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)

        centeredTitleClipView.translatesAutoresizingMaskIntoConstraints = false
        centeredTitleClipView.wantsLayer = true
        centeredTitleClipView.clipsToBounds = true
        centeredTitleClipView.layer?.masksToBounds = true
        activePillSurfaceView.addSubview(centeredTitleClipView)

        centeredTitleStack.addArrangedSubview(centeredFaviconBadge)
        centeredTitleStack.addArrangedSubview(activeDisplayLabel)
        centeredTitleClipView.addSubview(centeredTitleStack)

        // Left-aligned icon + editable URL field shown while editing
        editingIconView.translatesAutoresizingMaskIntoConstraints = false
        editingIconView.wantsLayer = true
        editingIconView.imageScaling = .scaleProportionallyDown
        editingIconView.image = AssetLoader.shared.symbol(named: "magnifyingglass", pointSize: 13.0, weight: .medium)
        editingIconView.isHidden = true
        activePillSurfaceView.addSubview(editingIconView)

        addressTextField.translatesAutoresizingMaskIntoConstraints = false
        addressTextField.wantsLayer = true
        addressTextField.isBordered = false
        addressTextField.drawsBackground = false
        addressTextField.focusRingType = .none
        addressTextField.font = NSFont.systemFont(ofSize: 13.0, weight: .regular)
        addressTextField.placeholderString = "Search or enter website name"
        addressTextField.cell?.usesSingleLineMode = true
        addressTextField.cell?.wraps = false
        addressTextField.cell?.isScrollable = true
        addressTextField.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        addressTextField.setContentHuggingPriority(.defaultLow, for: .horizontal)
        if #available(macOS 14.0, *) {
            addressTextField.contentType = .URL
        }
        addressTextField.delegate = self
        addressTextField.isHidden = true
        activePillSurfaceView.addSubview(addressTextField)

        // Right controls: hover Reload + Page Menu (or Stop X while loading)
        hoverReloadButton.translatesAutoresizingMaskIntoConstraints = false
        hoverReloadButton.wantsLayer = true
        hoverReloadButton.isBordered = false
        hoverReloadButton.imagePosition = .imageOnly
        hoverReloadButton.image = AssetLoader.shared.symbol(named: "arrow.clockwise", pointSize: 13.5, weight: .regular)
        hoverReloadButton.toolTip = "Reload This Page (⌘R)"
        hoverReloadButton.target = self
        hoverReloadButton.action = #selector(reloadClicked)
        hoverReloadButton.isHidden = true
        activePillSurfaceView.addSubview(hoverReloadButton)

        pageMenuButton.translatesAutoresizingMaskIntoConstraints = false
        pageMenuButton.wantsLayer = true
        pageMenuButton.isBordered = false
        pageMenuButton.imagePosition = .imageOnly
        pageMenuButton.image = Self.makePageMenuIcon()
        pageMenuButton.toolTip = "Page Menu"
        pageMenuButton.target = self
        pageMenuButton.action = #selector(pageMenuClicked)
        activePillSurfaceView.addSubview(pageMenuButton)

        progressBarHostView.translatesAutoresizingMaskIntoConstraints = false
        progressBarHostView.wantsLayer = true
        progressBarHostView.layer?.cornerRadius = SafariMetrics.tabInnerCornerRadius
        progressBarHostView.layer?.cornerCurve = .continuous
        progressBarHostView.layer?.masksToBounds = true
        progressBarHostView.layer?.zPosition = 30
        progressBarHostView.isHidden = true
        progressBarHostView.alphaValue = 0.0
        activePillSurfaceView.addSubview(progressBarHostView)

        progressBarLayer.anchorPoint = CGPoint(x: 0, y: 0)
        progressBarLayer.cornerRadius = 1.25
        progressBarHostView.layer?.addSublayer(progressBarLayer)

        let centerX = centeredTitleStack.centerXAnchor.constraint(equalTo: activePillSurfaceView.centerXAnchor)
        // Keep below `activeDisplayLabel`'s horizontal compression resistance (`.defaultLow` = 250) so long URLs
        // expand left to `leading = 10` before truncating, while short URLs remain centered in the pill.
        centerX.priority = .init(240)

        let titleLeading = centeredTitleStack.leadingAnchor.constraint(greaterThanOrEqualTo: activePillSurfaceView.leadingAnchor, constant: 10)
        let titleTrailing = centeredTitleStack.trailingAnchor.constraint(lessThanOrEqualTo: activePillSurfaceView.trailingAnchor, constant: -34)
        self.centeredTitleLeadingConstraint = titleLeading
        self.centeredTitleTrailingConstraint = titleTrailing

        let clipLeading = centeredTitleClipView.leadingAnchor.constraint(equalTo: activePillSurfaceView.leadingAnchor, constant: 10)
        clipLeading.priority = .init(999)
        let clipTrailing = centeredTitleClipView.trailingAnchor.constraint(equalTo: activePillSurfaceView.trailingAnchor, constant: -34)
        clipTrailing.priority = .init(999)
        self.centeredTitleClipLeadingConstraint = clipLeading
        self.centeredTitleClipTrailingConstraint = clipTrailing

        let addrLeading = addressTextField.leadingAnchor.constraint(equalTo: activePillSurfaceView.leadingAnchor, constant: 13)
        self.addressTextFieldLeadingConstraint = addrLeading
        let addrTrailing = addressTextField.trailingAnchor.constraint(equalTo: activePillSurfaceView.trailingAnchor, constant: -14)
        self.addressTextFieldTrailingConstraint = addrTrailing

        let editIconLeading = editingIconView.leadingAnchor.constraint(equalTo: activePillSurfaceView.leadingAnchor, constant: 10.5)
        self.editingIconLeadingConstraint = editIconLeading
        let compactPageTrailing = pageMenuButton.trailingAnchor.constraint(equalTo: activePillSurfaceView.trailingAnchor, constant: -11)
        let compactReloadTrailing = hoverReloadButton.trailingAnchor.constraint(equalTo: pageMenuButton.leadingAnchor, constant: -8)
        let standalonePageLeading = pageMenuButton.leadingAnchor.constraint(equalTo: activePillSurfaceView.leadingAnchor, constant: 11)
        let standaloneReloadTrailing = hoverReloadButton.trailingAnchor.constraint(equalTo: activePillSurfaceView.trailingAnchor, constant: -11)
        self.compactPageMenuTrailingConstraint = compactPageTrailing
        self.compactReloadTrailingConstraint = compactReloadTrailing
        self.standalonePageMenuLeadingConstraint = standalonePageLeading
        self.standaloneReloadTrailingConstraint = standaloneReloadTrailing

        distractionBadgeButton.translatesAutoresizingMaskIntoConstraints = false
        distractionBadgeButton.wantsLayer = true
        distractionBadgeButton.isBordered = false
        distractionBadgeButton.imagePosition = .imageOnly
        distractionBadgeButton.image = AssetLoader.shared.symbol(named: "eye.slash", pointSize: 13.0, weight: .medium)
        distractionBadgeButton.normalTintColor = NSColor.controlAccentColor
        distractionBadgeButton.hoverTintColor = NSColor.controlAccentColor
        distractionBadgeButton.target = self
        distractionBadgeButton.action = #selector(pageMenuClicked)
        distractionBadgeButton.isHidden = true
        activePillSurfaceView.addSubview(distractionBadgeButton)

        let compactBadgeTrailing = distractionBadgeButton.trailingAnchor.constraint(equalTo: pageMenuButton.leadingAnchor, constant: -6)
        let standaloneBadgeLeading = distractionBadgeButton.leadingAnchor.constraint(equalTo: pageMenuButton.trailingAnchor, constant: 6)
        self.compactBadgeTrailingConstraint = compactBadgeTrailing
        self.standaloneBadgeLeadingConstraint = standaloneBadgeLeading

        // Sound indicator: next to the Page Menu (left of it in compact, right of it in Separate/Vertical layouts).
        audioButton.translatesAutoresizingMaskIntoConstraints = false
        audioButton.wantsLayer = true
        audioButton.isBordered = false
        audioButton.imagePosition = .imageOnly
        audioButton.normalTintColor = NSColor.controlAccentColor
        audioButton.hoverTintColor = NSColor.controlAccentColor
        audioButton.target = self
        audioButton.action = #selector(audioButtonClicked)
        audioButton.isHidden = true
        activePillSurfaceView.addSubview(audioButton)
        let compactAudioTrailing = audioButton.trailingAnchor.constraint(equalTo: pageMenuButton.leadingAnchor, constant: -6)
        let standaloneAudioLeading = audioButton.leadingAnchor.constraint(equalTo: pageMenuButton.trailingAnchor, constant: 6)
        self.compactAudioTrailingConstraint = compactAudioTrailing
        self.standaloneAudioLeadingConstraint = standaloneAudioLeading
        NSLayoutConstraint.activate([
            compactAudioTrailing,
            audioButton.centerYAnchor.constraint(equalTo: activePillSurfaceView.centerYAnchor),
            audioButton.widthAnchor.constraint(equalToConstant: 18),
            audioButton.heightAnchor.constraint(equalToConstant: 18),
        ])

        distractionOverlayView.translatesAutoresizingMaskIntoConstraints = false
        distractionOverlayView.isHidden = true
        activePillSurfaceView.addSubview(distractionOverlayView)

        distractionIconView.translatesAutoresizingMaskIntoConstraints = false
        distractionIconView.image = AssetLoader.shared.symbol(named: "eye.slash.fill", pointSize: 13.5, weight: .medium)
        distractionOverlayView.addSubview(distractionIconView)

        distractionStatusLabel.translatesAutoresizingMaskIntoConstraints = false
        distractionStatusLabel.font = NSFont.systemFont(ofSize: 13.0, weight: .regular)
        distractionStatusLabel.lineBreakMode = .byTruncatingTail
        distractionOverlayView.addSubview(distractionStatusLabel)

        distractionCancelButton.translatesAutoresizingMaskIntoConstraints = false
        distractionCancelButton.wantsLayer = true
        distractionCancelButton.isBordered = false
        distractionCancelButton.imagePosition = .imageOnly
        distractionCancelButton.image = AssetLoader.shared.symbol(named: "xmark", pointSize: 12.0, weight: .regular)
        distractionCancelButton.toolTip = "Cancel"
        distractionCancelButton.target = self
        distractionCancelButton.action = #selector(distractionCancelClicked)
        distractionOverlayView.addSubview(distractionCancelButton)

        distractionDoneButton.translatesAutoresizingMaskIntoConstraints = false
        distractionDoneButton.wantsLayer = true
        distractionDoneButton.isBordered = false
        distractionDoneButton.imagePosition = .imageOnly
        distractionDoneButton.image = AssetLoader.shared.symbol(named: "checkmark", pointSize: 12.0, weight: .regular)
        distractionDoneButton.toolTip = "Done"
        distractionDoneButton.isEnabled = false
        distractionDoneButton.target = self
        distractionDoneButton.action = #selector(distractionDoneClicked)
        distractionOverlayView.addSubview(distractionDoneButton)

        NSLayoutConstraint.activate([
            compactBadgeTrailing,
            distractionBadgeButton.centerYAnchor.constraint(equalTo: activePillSurfaceView.centerYAnchor),
            distractionBadgeButton.widthAnchor.constraint(equalToConstant: 18),
            distractionBadgeButton.heightAnchor.constraint(equalToConstant: 18),

            distractionOverlayView.leadingAnchor.constraint(equalTo: activePillSurfaceView.leadingAnchor),
            distractionOverlayView.trailingAnchor.constraint(equalTo: activePillSurfaceView.trailingAnchor),
            distractionOverlayView.topAnchor.constraint(equalTo: activePillSurfaceView.topAnchor),
            distractionOverlayView.bottomAnchor.constraint(equalTo: activePillSurfaceView.bottomAnchor),

            distractionIconView.leadingAnchor.constraint(equalTo: distractionOverlayView.leadingAnchor, constant: 12),
            distractionIconView.centerYAnchor.constraint(equalTo: distractionOverlayView.centerYAnchor),
            distractionIconView.widthAnchor.constraint(equalToConstant: 15),
            distractionIconView.heightAnchor.constraint(equalToConstant: 15),

            distractionStatusLabel.leadingAnchor.constraint(equalTo: distractionIconView.trailingAnchor, constant: 8),
            distractionStatusLabel.centerYAnchor.constraint(equalTo: distractionOverlayView.centerYAnchor),
            distractionStatusLabel.trailingAnchor.constraint(lessThanOrEqualTo: distractionCancelButton.leadingAnchor, constant: -8),

            distractionDoneButton.trailingAnchor.constraint(equalTo: distractionOverlayView.trailingAnchor, constant: -10),
            distractionDoneButton.centerYAnchor.constraint(equalTo: distractionOverlayView.centerYAnchor),
            distractionDoneButton.widthAnchor.constraint(equalToConstant: 20),
            distractionDoneButton.heightAnchor.constraint(equalToConstant: 20),

            distractionCancelButton.trailingAnchor.constraint(equalTo: distractionDoneButton.leadingAnchor, constant: -6),
            distractionCancelButton.centerYAnchor.constraint(equalTo: distractionOverlayView.centerYAnchor),
            distractionCancelButton.widthAnchor.constraint(equalToConstant: 20),
            distractionCancelButton.heightAnchor.constraint(equalToConstant: 20)
        ])

        NSLayoutConstraint.activate([
            activeCloseButton.leadingAnchor.constraint(equalTo: activePillSurfaceView.leadingAnchor, constant: 8),
            activeCloseButton.centerYAnchor.constraint(equalTo: activePillSurfaceView.centerYAnchor),
            activeCloseButton.widthAnchor.constraint(equalToConstant: 15),
            activeCloseButton.heightAnchor.constraint(equalToConstant: 15),

            centeredTitleClipView.topAnchor.constraint(equalTo: activePillSurfaceView.topAnchor),
            centeredTitleClipView.bottomAnchor.constraint(equalTo: activePillSurfaceView.bottomAnchor),
            clipLeading,
            clipTrailing,

            centerX,
            centeredTitleStack.centerYAnchor.constraint(equalTo: activePillSurfaceView.centerYAnchor),
            titleLeading,
            titleTrailing,

            editIconLeading,
            editingIconView.centerYAnchor.constraint(equalTo: activePillSurfaceView.centerYAnchor),
            editingIconView.widthAnchor.constraint(equalToConstant: 16),
            editingIconView.heightAnchor.constraint(equalToConstant: 16),

            addrLeading,
            addrTrailing,
            addressTextField.centerYAnchor.constraint(equalTo: activePillSurfaceView.centerYAnchor),

            compactReloadTrailing,
            hoverReloadButton.centerYAnchor.constraint(equalTo: activePillSurfaceView.centerYAnchor),
            hoverReloadButton.widthAnchor.constraint(equalToConstant: 18),
            hoverReloadButton.heightAnchor.constraint(equalToConstant: 18),

            compactPageTrailing,
            pageMenuButton.centerYAnchor.constraint(equalTo: activePillSurfaceView.centerYAnchor),
            pageMenuButton.widthAnchor.constraint(equalToConstant: 18),
            pageMenuButton.heightAnchor.constraint(equalToConstant: 18),

            progressBarHostView.leadingAnchor.constraint(equalTo: activePillSurfaceView.leadingAnchor),
            progressBarHostView.trailingAnchor.constraint(equalTo: activePillSurfaceView.trailingAnchor),
            progressBarHostView.topAnchor.constraint(equalTo: activePillSurfaceView.topAnchor),
            progressBarHostView.bottomAnchor.constraint(equalTo: activePillSurfaceView.bottomAnchor)
        ])
    }

    private static func makePageMenuIcon() -> NSImage {
        let img = NSImage(size: NSSize(width: 14, height: 11), flipped: true) { _ in
            NSColor.labelColor.setStroke()
            let lines: [(CGFloat, CGFloat)] = [(1.5, 11.5), (5.5, 11.5), (9.5, 7.5)]
            for (y, w) in lines {
                let p = NSBezierPath()
                p.lineWidth = 1.45
                p.lineCapStyle = .round
                p.move(to: NSPoint(x: 1.2, y: y))
                p.line(to: NSPoint(x: 1.2 + w, y: y))
                p.stroke()
            }
            return true
        }
        img.isTemplate = true
        return img
    }

    // MARK: - Active & Inactive Tab Click, In-Track Reorder & Cross-Window Tear-Off (1:1 Safari macOS 27)

    private func handleActivePillMouseDown(_ event: NSEvent) {
        cancelTabSwitchOverlays(restoreActiveContent: true)
        if isDistractionControlActive { return }
        let pt = activePillSurfaceView.convert(event.locationInWindow, from: nil)
        if !activeCloseButton.isHidden && activeCloseButton.frame.insetBy(dx: -4, dy: -4).contains(pt) { return }
        if !pageMenuButton.isHidden && pageMenuButton.frame.insetBy(dx: -3, dy: -3).contains(pt) { return }
        if !distractionBadgeButton.isHidden && distractionBadgeButton.frame.insetBy(dx: -3, dy: -3).contains(pt) { return }
        if !audioButton.isHidden && audioButton.frame.insetBy(dx: -3, dy: -3).contains(pt) { return }
        if !hoverReloadButton.isHidden && hoverReloadButton.frame.insetBy(dx: -3, dy: -3).contains(pt) { return }

        if isEditingAddress {
            return
        }

        guard let win = window else {
            focusAddressBar()
            return
        }

        let start = event.locationInWindow
        win.isMovable = false
        while let next = win.nextEvent(matching: [.leftMouseDragged, .leftMouseUp]) {
            if next.type == .leftMouseUp {
                let mods = event.modifierFlags.intersection([.command, .shift])
                if !mods.isEmpty && !singleAddressOnlyMode && items.count >= 2 && !activeTabID.isEmpty {
                    onModifyTabSelection?(activeTabID, mods)
                    return
                }
                focusAddressBar()
                return
            }
            let dx = next.locationInWindow.x - start.x
            let dy = next.locationInWindow.y - start.y
            if hypot(dx, dy) > 5.0 {
                if !singleAddressOnlyMode && items.count >= 2 {
                    runUnifiedTabDragLoop(
                        tabID: activeTabID,
                        isActive: true,
                        initialEvent: event,
                        triggerEvent: next,
                        draggedView: activePillSurfaceView
                    )
                    return
                }
                if items.count == 1 && canTearOffSingleTab?() == true {
                    triggerTearOff(tabID: activeTabID, draggedView: activePillSurfaceView)
                    return
                }
                // Single tab in sole window: consume drag without hijacking window move!
                while let drain = win.nextEvent(matching: [.leftMouseDragged, .leftMouseUp]) {
                    if drain.type == .leftMouseUp { break }
                }
                return
            }
        }
    }

    private func handleInactiveTabMouseDown(view: CompactInactiveTabView, tabID: String, event: NSEvent) {
        guard let win = window else {
            endAddressEditing()
            onSelectTab?(tabID)
            return
        }

        let start = event.locationInWindow
        win.isMovable = false
        while let next = win.nextEvent(matching: [.leftMouseDragged, .leftMouseUp]) {
            if next.type == .leftMouseUp {
                let pt = view.convert(next.locationInWindow, from: nil)
                if view.bounds.contains(pt) {
                    endAddressEditing()
                    let mods = event.modifierFlags.intersection([.command, .shift])
                    if !mods.isEmpty && items.count >= 2 {
                        onModifyTabSelection?(tabID, mods)
                    } else {
                        onSelectTab?(tabID)
                    }
                }
                return
            }
            let dx = next.locationInWindow.x - start.x
            let dy = next.locationInWindow.y - start.y
            if hypot(dx, dy) > 5.0 {
                guard items.count >= 2 else { return }
                runUnifiedTabDragLoop(
                    tabID: tabID,
                    isActive: false,
                    initialEvent: event,
                    triggerEvent: next,
                    draggedView: view
                )
                return
            }
        }
    }

    private func runUnifiedTabDragLoop(
        tabID: String,
        isActive: Bool,
        initialEvent: NSEvent,
        triggerEvent: NSEvent,
        draggedView: NSView
    ) {
        guard let win = window, items.count >= 2 else { return }
        win.isMovable = false
        compactDraggingTabId = tabID
        compactDragStartX = initialEvent.locationInWindow.x
        compactDragStartOriginX = draggedView.frame.origin.x
        let initialOrder = items.map(\.id)

        let inactiveView = draggedView as? CompactInactiveTabView
        if !isActive {
            if isEditingAddress {
                pendingAnimatedFocusRing = true
                let ringFrame = lastActiveTargetFrame.width > 10 ? lastActiveTargetFrame : activePillSurfaceView.frame
                let geom = focusRingGeometry(forPillFrame: ringFrame)
                focusRingOverlay.setFocusRing(frame: geom.rect, lineWidth: geom.lineWidth, visible: false, animated: false)
            }
            inactiveView?.isDraggingElevated = true
            draggedView.layer?.zPosition = 25
            trackHostView.addSubview(draggedView, positioned: .above, relativeTo: activePillSurfaceView)
        } else {
            draggedView.layer?.zPosition = 25
        }

        let minXBound: CGFloat = isActive ? 2.5 : 0.0
        let maxXBound: CGFloat = max(minXBound, trackHostView.bounds.width - draggedView.frame.width - (isActive ? 2.5 : 0.0))

        // Vertical tear-off hysteresis band around the 36pt track (exact Safari macOS 27 feel)
        let tearOffTopY: CGFloat = -16.0
        let tearOffBottomY: CGFloat = SafariMetrics.tabPillHeight + 16.0
        let tearOffHorizPad: CGFloat = 26.0

        var toreOff = false

        func processDragEvent(_ ev: NSEvent) -> Bool {
            let ptInTrack = trackHostView.convert(ev.locationInWindow, from: nil)
            let outsideVertically = (ptInTrack.y < tearOffTopY || ptInTrack.y > tearOffBottomY)
            let outsideHorizontally = (ptInTrack.x < -tearOffHorizPad || ptInTrack.x > trackHostView.bounds.width + tearOffHorizPad)

            if outsideVertically || outsideHorizontally {
                toreOff = true
                return false
            }

            let dx = ev.locationInWindow.x - compactDragStartX
            let targetX = max(minXBound, min(maxXBound, compactDragStartOriginX + dx))
            draggedView.layer?.removeAllAnimations()
            draggedView.frame.origin.x = targetX
            checkCompactDragSwap(draggedId: tabID, draggedFrame: draggedView.frame)
            return true
        }

        if processDragEvent(triggerEvent) {
            while let next = win.nextEvent(matching: [.leftMouseDragged, .leftMouseUp]) {
                if next.type == .leftMouseUp { break }
                if !processDragEvent(next) { break }
            }
        }

        let finalOrder = items.map(\.id)

        if toreOff {
            let pillRectInScreen = pillScreenRect(for: draggedView, isActive: isActive)
            inactiveView?.isDraggingElevated = false
            draggedView.layer?.zPosition = isActive ? 10 : 0
            if let inactiveView {
                trackHostView.addSubview(inactiveView, positioned: .below, relativeTo: activePillSurfaceView)
            }
            compactDraggingTabId = nil
            if finalOrder != initialOrder {
                onReorderTabs?(finalOrder)
            }
            triggerTearOff(tabID: tabID, explicitPillRectInScreen: pillRectInScreen)
            return
        }

        inactiveView?.isDraggingElevated = false
        draggedView.layer?.zPosition = isActive ? 10 : 0
        if let inactiveView {
            trackHostView.addSubview(inactiveView, positioned: .below, relativeTo: activePillSurfaceView)
        }
        compactDraggingTabId = nil
        layoutSlots(animated: true)
        if finalOrder != initialOrder {
            onReorderTabs?(finalOrder)
        }
    }

    private func pillScreenRect(for view: NSView, isActive: Bool) -> NSRect {
        guard let win = window else { return .zero }
        let localRect = isActive
            ? view.bounds
            : NSRect(
                x: 2.5,
                y: 2.5,
                width: max(40.0, view.bounds.width - 5.0),
                height: SafariMetrics.tabInnerHeight
            )
        let winRect = view.convert(localRect, to: nil)
        return win.convertToScreen(winRect)
    }

    private func triggerTearOff(
        tabID: String,
        draggedView: NSView? = nil,
        explicitPillRectInScreen: NSRect? = nil
    ) {
        let pillRect: NSRect
        if let explicitPillRectInScreen {
            pillRect = explicitPillRectInScreen
        } else if let draggedView {
            pillRect = pillScreenRect(for: draggedView, isActive: (tabID == activeTabID))
        } else {
            pillRect = screenRectForTab(id: tabID) ?? .zero
        }
        let mouseScreen = NSEvent.mouseLocation
        let cursorOffset = NSPoint(
            x: max(12.0, min(pillRect.width - 12.0, mouseScreen.x - pillRect.minX)),
            y: max(6.0, min(pillRect.height - 6.0, mouseScreen.y - pillRect.minY))
        )
        onBeginTabTearOff?(tabID, pillRect, cursorOffset, mouseScreen)
    }

    private func checkCompactDragSwap(draggedId: String, draggedFrame: NSRect) {
        guard let fromIdx = items.firstIndex(where: { $0.id == draggedId }) else { return }
        let draggedPinned = items[fromIdx].isPinned
        let viewForTab: (String) -> NSView? = { [weak self] id in
            guard let self else { return nil }
            if id == self.activeTabID { return self.activePillSurfaceView }
            return self.inactiveTabViews.first(where: { $0.tabID == id })
        }

        // Compare leading edge (moving left) / trailing edge (moving right) against each neighbour's midpoint.
        // Unlike comparing midX-to-midX, this works reliably when the active pill is much wider than inactive slots
        // and is mathematically oscillation-free because the neighbour shifts by `draggedFrame.width` on swap.
        var targetIdx: Int? = nil
        if fromIdx > 0 {
            for idx in stride(from: fromIdx - 1, through: 0, by: -1) {
                let other = items[idx]
                guard other.isPinned == draggedPinned, let otherView = viewForTab(other.id) else { continue }
                if draggedFrame.minX < otherView.frame.midX - 2.0 {
                    targetIdx = idx
                } else {
                    break
                }
            }
        }
        if targetIdx == nil && fromIdx + 1 < items.count {
            for idx in (fromIdx + 1)..<items.count {
                let other = items[idx]
                guard other.isPinned == draggedPinned, let otherView = viewForTab(other.id) else { continue }
                if draggedFrame.maxX > otherView.frame.midX + 2.0 {
                    targetIdx = idx
                } else {
                    break
                }
            }
        }

        guard let newIdx = targetIdx, newIdx != fromIdx else { return }
        let moved = items.remove(at: fromIdx)
        items.insert(moved, at: newIdx)
        let byId = Dictionary(uniqueKeysWithValues: inactiveTabViews.map { ($0.tabID, $0) })
        inactiveTabViews = items.filter { $0.id != activeTabID }.compactMap { byId[$0.id] }
        layoutSlots(animated: true)
    }

    // MARK: - Cross-Window Drag & Drop Slot Management

    func setTearOffHiddenTab(id: String?, animated: Bool = true) {
        guard hiddenDraggedTabID != id else { return }
        hiddenDraggedTabID = id
        rebuildAndLayout(forceAnimated: animated)
    }

    func updateExternalDropPlaceholder(tabID: String, insertionIndex: Int) {
        let clamped = max(0, min(displayedItems.count, insertionIndex))
        if let existing = externalDropPlaceholder, existing.tabID == tabID && existing.index == clamped {
            return
        }
        externalDropPlaceholder = (tabID, clamped)
        rebuildAndLayout(forceAnimated: true)
    }

    func clearExternalTabDropPlaceholder(animated: Bool = true) {
        guard externalDropPlaceholder != nil else { return }
        externalDropPlaceholder = nil
        lastExternalPlaceholderSlotRectInTrack = .zero
        rebuildAndLayout(forceAnimated: animated)
    }

    func resolvedDropSlotRectInScreen() -> NSRect? {
        guard let win = window, lastExternalPlaceholderSlotRectInTrack.width > 10 else { return nil }
        let rectInWin = trackHostView.convert(lastExternalPlaceholderSlotRectInTrack, to: nil)
        return win.convertToScreen(rectInWin)
    }

    func screenRectForTab(id: String) -> NSRect? {
        if id == activeTabID && !activePillSurfaceView.isHidden {
            return pillScreenRect(for: activePillSurfaceView, isActive: true)
        }
        if let inactive = inactiveTabViews.first(where: { $0.tabID == id }) {
            return pillScreenRect(for: inactive, isActive: false)
        }
        if let dropRect = resolvedDropSlotRectInScreen() {
            return dropRect
        }
        return pillScreenRect(for: activePillSurfaceView, isActive: true)
    }

    func dropHitTest(
        atScreenPoint screenPt: NSPoint,
        extraVerticalHysteresis: CGFloat = 0.0
    ) -> (insertionIndex: Int, slotRectInScreen: NSRect)? {
        guard let win = window else { return nil }
        let ptInWin = win.convertPoint(fromScreen: screenPt)
        let ptInSelf = convert(ptInWin, from: nil)

        // Generous magnetic drop zone spanning the toolbar tab track area (exact Safari macOS 27 ergonomics)
        let hitRect = NSRect(
            x: bounds.minX - 24.0,
            y: bounds.minY - (28.0 + extraVerticalHysteresis),
            width: bounds.width + 48.0,
            height: bounds.height + 52.0 + extraVerticalHysteresis * 2.0
        )
        guard hitRect.contains(ptInSelf) else { return nil }

        let visible = displayedItems
        let totalSlots = visible.count + 1
        let expandedW = computeFillWidth(forSlotCount: totalSlots)
        let expandedCenterOffset = computeTrackCenterOffset(slotCount: totalSlots, trackWidth: expandedW)
        let expandedMinX = (bounds.width - expandedW) * 0.5 + expandedCenterOffset
        let relX = ptInSelf.x - expandedMinX

        // Insertion index = the hypothetical (N + 1)-slot layout whose placeholder centre is nearest the cursor.
        // Using the real per-slot widths (pinned slots are narrow) keeps drop slots identical to the drawn slots.
        var insertionIndex = 0
        var bestDistance = CGFloat.greatestFiniteMagnitude
        for k in 0...visible.count {
            let g = computeHypotheticalPlaceholderGeometry(totalSlots: totalSlots, trackWidth: expandedW, insertionIndex: k, visibleItems: visible)
            let d = abs(relX - (g.x + g.width * 0.5))
            if d < bestDistance - 0.001 { bestDistance = d; insertionIndex = k }
        }

        // Compute exact target 31pt pill rect in screen coordinates for that insertion index
        let slotLocalInTrack: NSRect
        if let currentPH = externalDropPlaceholder, currentPH.index == insertionIndex, lastExternalPlaceholderSlotRectInTrack.width > 10 {
            slotLocalInTrack = lastExternalPlaceholderSlotRectInTrack
            let rectInWin = trackHostView.convert(slotLocalInTrack, to: nil)
            return (insertionIndex, win.convertToScreen(rectInWin))
        } else {
            let (slotX, slotW) = computeHypotheticalPlaceholderGeometry(
                totalSlots: totalSlots,
                trackWidth: expandedW,
                insertionIndex: insertionIndex,
                visibleItems: visible
            )
            let rectInSelf = NSRect(
                x: expandedMinX + slotX + 2.5,
                y: 2.5,
                width: max(40.0, slotW - 5.0),
                height: SafariMetrics.tabInnerHeight
            )
            let rectInWin = convert(rectInSelf, to: nil)
            return (insertionIndex, win.convertToScreen(rectInWin))
        }
    }

    /// Width model shared by `layoutSlots`, drop hit-testing and the drop placeholder, so drawn slots and drop slots
    /// Exact macOS 27.3 Safari Compact tab-width solver:
    /// - Pinned inactive tabs stay `36 pt` (shrinking only when crowded), separated from regular tabs by `4 pt`.
    /// - Regular tabs have `1 pt` inter-tab gap.
    /// - When filling the track (`equalW < min(280, floor(w / 3))`), the active tab reserves `min(280, floor(w / 3))`
    ///   while inactive tabs share the remaining width evenly (verified to 0.0 pt across 800..1600 pt & 1..10 tabs).
    static func slotMetrics(trackWidth w: CGFloat, totalSlots: Int, inactivePinnedCount: Int, hasVisibleActive: Bool)
        -> (pinnedW: CGFloat, activeW: CGFloat, eachOtherW: CGFloat) {
        let pinnedW: CGFloat = inactivePinnedCount > 0
            ? min(36.0, max(12.0, floor((w - 120.0) / CGFloat(inactivePinnedCount))))
            : 36.0
        let regularSlots = max(0, totalSlots - inactivePinnedCount)
        let regularInactiveCount = max(0, regularSlots - (hasVisibleActive ? 1 : 0))
        let pinnedGap: CGFloat = (inactivePinnedCount > 0 && regularSlots > 0) ? SafariMetrics.pinnedGroupGap : 0.0
        let interGaps: CGFloat = CGFloat(max(0, regularSlots - 1)) * SafariMetrics.tabPillSpacing
        let remainingW = max(0.0, w - CGFloat(inactivePinnedCount) * pinnedW - pinnedGap - interGaps)
        let equalW = regularSlots > 0 ? floor(remainingW / CGFloat(regularSlots)) : 0
        if hasVisibleActive && regularInactiveCount > 0 {
            let activeMin = SafariMetrics.compactActiveMinWidth(forAvailableSlotWidth: w)
            let maxActiveAllowed = max(equalW, remainingW - 24.0 * CGFloat(regularInactiveCount))
            let activeW = min(maxActiveAllowed, max(equalW, activeMin))
            let eachOtherW = floor(max(0.0, remainingW - activeW) / CGFloat(regularInactiveCount))
            return (pinnedW, activeW, eachOtherW)
        }
        let activeW: CGFloat = hasVisibleActive ? equalW : 0
        let eachOtherW: CGFloat = regularInactiveCount > 0 ? equalW : 0
        return (pinnedW, activeW, eachOtherW)
    }

    func computeHypotheticalPlaceholderGeometry(
        totalSlots: Int,
        trackWidth w: CGFloat,
        insertionIndex: Int,
        visibleItems: [TabPresentationItem]
    ) -> (x: CGFloat, width: CGFloat) {
        let hasActiveInVisible = visibleItems.contains(where: { $0.isActive })
        let inactivePinned = visibleItems.filter { $0.isPinned && !$0.isActive }.count
        var m = Self.slotMetrics(trackWidth: w, totalSlots: totalSlots, inactivePinnedCount: inactivePinned, hasVisibleActive: hasActiveInVisible)
        if inactivePinned == 0, !hasActiveInVisible || totalSlots <= 1 {
            // No active pill and no pinned tabs: the hypothetical track is split into exact equal slots.
            let equalW = w / CGFloat(max(1, totalSlots))
            m = (m.pinnedW, equalW, equalW)
        }
        // The placeholder is a regular inactive slot of width `eachOtherW`; every real tab keeps its own slot width.
        var curX: CGFloat = 0.0
        for slotIdx in 0..<totalSlots {
            if slotIdx == insertionIndex { return (curX, m.eachOtherW) }
            let itemIdx = slotIdx < insertionIndex ? slotIdx : slotIdx - 1
            let isInactivePinned: Bool
            if itemIdx < visibleItems.count {
                let it = visibleItems[itemIdx]
                isInactivePinned = it.isPinned && !it.isActive
                curX += it.isActive ? m.activeW : (it.isPinned ? m.pinnedW : m.eachOtherW)
            } else {
                isInactivePinned = false
                curX += m.eachOtherW
            }
            if slotIdx + 1 < totalSlots && (hasActiveInVisible || inactivePinned > 0) {
                let nextIdx = (slotIdx + 1) < insertionIndex ? (slotIdx + 1) : (slotIdx)
                let nextIsRegular: Bool = (slotIdx + 1 == insertionIndex)
                    || (nextIdx >= visibleItems.count)
                    || !(visibleItems[nextIdx].isPinned && !visibleItems[nextIdx].isActive)
                if isInactivePinned && nextIsRegular {
                    curX += SafariMetrics.pinnedGroupGap
                } else if !isInactivePinned && nextIsRegular {
                    curX += SafariMetrics.tabPillSpacing
                }
            }
        }
        return (curX, m.eachOtherW)
    }

    // MARK: - Tracking Areas & Hover

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let activePillTrackingArea { removeTrackingArea(activePillTrackingArea) }
        let area = NSTrackingArea(
            rect: bounds,
            options: [.mouseEnteredAndExited, .mouseMoved, .activeAlways, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(area)
        activePillTrackingArea = area
    }

    override func mouseEntered(with event: NSEvent) { updateHoverState(event: event) }
    override func mouseMoved(with event: NSEvent) { updateHoverState(event: event) }

    override func mouseExited(with event: NSEvent) {
        if isActivePillHovered {
            isActivePillHovered = false
            updateActiveHoverControls(animateIconRestore: true)
        }
        // Exact Safari hover-locked close release (`06_close_inactive.png`): once the pointer exits the
        // tab bar, release frozen widths and smoothly spring-expand remaining tabs back to fill.
        if hoverLockedRegularSlotWidth != nil || hoverLockedActiveSlotWidth != nil {
            clearHoverCloseLock(relayoutAnimated: true)
        }
    }

    private func clearHoverCloseLock(relayoutAnimated: Bool) {
        guard hoverLockedRegularSlotWidth != nil || hoverLockedActiveSlotWidth != nil || hoverLockedTrackMinX != nil else { return }
        hoverLockedRegularSlotWidth = nil
        hoverLockedActiveSlotWidth = nil
        hoverLockedTrackMinX = nil
        if relayoutAnimated {
            rebuildAndLayout(forceAnimated: true)
        }
    }

    private func updateHoverState(event: NSEvent) {
        let ptInHost = trackHostView.convert(event.locationInWindow, from: nil)
        let inActive = activePillSurfaceView.frame.contains(ptInHost)
        if inActive != isActivePillHovered {
            let exitingHover = isActivePillHovered && !inActive
            isActivePillHovered = inActive
            updateActiveHoverControls(animateIconRestore: exitingHover)
        }
    }

    func setActiveHoverForTesting(_ hovered: Bool) -> (labelFrameInPill: NSRect, clipFrameInPill: NSRect) {
        isActivePillHovered = hovered
        updateActiveHoverControls(animateIconRestore: false)
        activePillSurfaceView.layoutSubtreeIfNeeded()
        let labelInPill = centeredTitleStack.convert(centeredTitleStack.bounds, to: activePillSurfaceView)
        let clipInPill = centeredTitleClipView.frame
        return (labelInPill, clipInPill)
    }

    func debugSetActivePillHovered(_ hovered: Bool) {
        isActivePillHovered = hovered
        updateActiveHoverControls(animateIconRestore: false)
        activePillSurfaceView.layoutSubtreeIfNeeded()
    }

    private func updateActiveHoverControls(animateIconRestore: Bool = false) {
        NSAnimationContext.beginGrouping()
        NSAnimationContext.current.duration = 0
        NSAnimationContext.current.allowsImplicitAnimation = false
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        defer {
            CATransaction.commit()
            NSAnimationContext.endGrouping()
        }
        let isMultiTab = items.count > 1
        let isStandalone = singleAddressOnlyMode
        // A click switches tabs with the pointer still there, so the arriving pill turns hovered while it glides.
        // Its close and reload buttons would ride across the other tabs' labels; they wait for the glide to end
        // (cancelTabSwitchOverlays fades them in).
        let hovered = isActivePillHovered && !isTabSwitchContentCrossfading
        let showHoverVisuals = hovered && !isEditingAddress
        let activeIsPinned = items.first(where: { $0.isActive })?.isPinned ?? false
        let showCloseButton = hovered && isMultiTab && !activeIsPinned && !isStandalone && !isTabOverviewActive
        let wasCloseShown = !activeCloseButton.isHidden
        if !showCloseButton {
            activeCloseButton.layer?.removeAllAnimations()
        }
        activeCloseButton.isHidden = !showCloseButton
        editingIconView.isHidden = !isEditingAddress || showCloseButton
        // NEVER show Reload or Page Menu on a Start Page, History Page, or Tab Overview; keep Page Menu visible on webpages.
        let hidePageControls = activeIsStartPage || isTabOverviewActive
        let showStopUI = activeIsLoading && isShowingLoadingUI

        // Exact macOS 27.3 Safari layout split (`sep3_unfoc` & `vert3` vs `c1_hover` & `c5_hover_act`):
        // - Separate / Vertical (`singleAddressOnlyMode`): Page Menu on LEFT, Reload ALWAYS visible on RIGHT (or Stop X).
        // - Compact mode: Page Menu on RIGHT, Reload appears ONLY on hover directly left of Page Menu.
        compactPageMenuTrailingConstraint?.isActive = !isStandalone
        compactReloadTrailingConstraint?.isActive = !isStandalone
        standalonePageMenuLeadingConstraint?.isActive = isStandalone
        standaloneReloadTrailingConstraint?.isActive = isStandalone
        compactBadgeTrailingConstraint?.isActive = !isStandalone
        standaloneBadgeLeadingConstraint?.isActive = isStandalone
        compactAudioTrailingConstraint?.isActive = !isStandalone
        standaloneAudioLeadingConstraint?.isActive = isStandalone
        let showAudio = activeAudioState != .none && !hidePageControls && !isEditingAddress && !isDistractionControlActive
        audioButton.isHidden = !showAudio
        if showAudio {
            audioButton.image = AssetLoader.shared.symbol(named: activeAudioState.symbolName, pointSize: 13.0, weight: .medium)
            audioButton.toolTip = activeAudioState.toolTip
        }
        // Each indicator left of the Page Menu (badge, speaker) takes 24 pt of the pill.
        let audioShift: CGFloat = showAudio ? 24 : 0
        compactBadgeTrailingConstraint?.constant = -6 - audioShift
        standaloneBadgeLeadingConstraint?.constant = 6 + audioShift

        if isDistractionControlActive {
            distractionOverlayView.isHidden = false
            centeredTitleClipView.isHidden = true
            addressTextField.isHidden = true
            editingIconView.isHidden = true
            activeCloseButton.isHidden = true
            hoverReloadButton.isHidden = true
            pageMenuButton.isHidden = true
            distractionBadgeButton.isHidden = true
        } else {
            distractionOverlayView.isHidden = true
            centeredTitleClipView.isHidden = isEditingAddress
            if isStandalone {
                let showPageMenu = !hidePageControls && !isTabOverviewActive
                pageMenuButton.isHidden = !showPageMenu
                pageMenuButton.image = Self.makePageMenuIcon()
                pageMenuButton.toolTip = "Page Menu"
                hoverReloadButton.isHidden = hidePageControls && !showStopUI
                hoverReloadButton.image = showStopUI
                    ? AssetLoader.shared.symbol(named: "xmark", pointSize: 13.0, weight: .regular)
                    : AssetLoader.shared.symbol(named: "arrow.clockwise", pointSize: 13.5, weight: .regular)
                hoverReloadButton.toolTip = showStopUI ? "Stop Loading" : "Reload This Page (⌘R)"
                let showBadge = hiddenDistractingItemsCount > 0 && showPageMenu && !isEditingAddress
                distractionBadgeButton.isHidden = !showBadge
                editingIconLeadingConstraint?.constant = showPageMenu ? 34.0 : 10.5
                addressTextFieldLeadingConstraint?.constant = showPageMenu ? 54.0 : 32.0
                addressTextFieldTrailingConstraint?.constant = hoverReloadButton.isHidden ? -14 : -38
            } else {
                let showBadge = hiddenDistractingItemsCount > 0 && !hidePageControls && !isTabOverviewActive && !isEditingAddress
                distractionBadgeButton.isHidden = !showBadge
                let icons = CGFloat((showBadge ? 1 : 0) + (showAudio ? 1 : 0))
                compactReloadTrailingConstraint?.constant = icons > 0 ? -6 - 24 * icons : -8
                hoverReloadButton.isHidden = !((hovered || showStopUI) && !hidePageControls)
                hoverReloadButton.image = showStopUI
                    ? AssetLoader.shared.symbol(named: "xmark", pointSize: 13.0, weight: .regular)
                    : AssetLoader.shared.symbol(named: "arrow.clockwise", pointSize: 13.5, weight: .regular)
                hoverReloadButton.toolTip = showStopUI ? "Stop Loading" : "Reload This Page (⌘R)"
                pageMenuButton.isHidden = hidePageControls || isTabOverviewActive
                pageMenuButton.image = Self.makePageMenuIcon()
                pageMenuButton.toolTip = "Page Menu"
                editingIconLeadingConstraint?.constant = 10.5
                addressTextFieldLeadingConstraint?.constant = 32.0
                if !hidePageControls {
                    addressTextFieldTrailingConstraint?.constant = -59
                } else if !pageMenuButton.isHidden {
                    addressTextFieldTrailingConstraint?.constant = -36
                } else {
                    addressTextFieldTrailingConstraint?.constant = -14
                }
            }
        }

        // Exact macOS 27.3 Safari (`12_hover_active.png` #66..#72): when exiting hover on a multi-tab active pill,
        // the leading globe/favicon smoothly fades back in over ~120ms as the `×` button disappears.
        if animateIconRestore && wasCloseShown && !showCloseButton && !MotionPreference.reduced {
            let targetView: NSView = isEditingAddress ? editingIconView : centeredFaviconBadge
            if !targetView.isHidden, let layer = targetView.layer {
                let fade = CABasicAnimation(keyPath: "opacity")
                fade.preferFullRefreshRate()
                fade.fromValue = 0.0
                fade.toValue = 1.0
                fade.duration = SafariMetrics.activeHoverFaviconFadeInDuration
                fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
                layer.add(fade, forKey: "safariHoverIconRestore")
            }
        }

        // Instant hover tint on enter/exit matching reference
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        activePillHoverTintView.alphaValue = showHoverVisuals ? 1.0 : 0.0
        CATransaction.commit()

        // Keep the label position static on hover; adjust only the clip bounds so hover controls
        // (close button / reload icon) clip overlapping label edges instead of shifting the text.
        if isStandalone {
            let leadPad: CGFloat = pageMenuButton.isHidden ? 10 : 34 + (audioButton.isHidden ? 0 : 24)
            let trailPad: CGFloat = hoverReloadButton.isHidden ? -12 : -34
            centeredTitleLeadingConstraint?.constant = leadPad
            centeredTitleTrailingConstraint?.constant = trailPad
            centeredTitleClipLeadingConstraint?.constant = leadPad
            centeredTitleClipTrailingConstraint?.constant = trailPad
        } else {
            let extra = CGFloat((distractionBadgeButton.isHidden ? 0 : 1) + (audioButton.isHidden ? 0 : 1)) * 22
            let hasBadge = extra > 0
            // Lay the title out inside the same bounds the hover controls leave free: a title that still fits stays
            // put (centred), a longer one truncates with an ellipsis instead of being sliced mid-glyph under the
            // close / reload buttons.
            let hoverLead: CGFloat = activeCloseButton.isHidden ? 10 : 28
            let restTrail: CGFloat = pageMenuButton.isHidden ? -12 : -34 - extra
            centeredTitleLeadingConstraint?.constant = hoverLead
            centeredTitleTrailingConstraint?.constant = hoverReloadButton.isHidden ? restTrail : -60 - extra
            centeredTitleClipLeadingConstraint?.constant = hoverLead
            if !hoverReloadButton.isHidden {
                centeredTitleClipTrailingConstraint?.constant = -60 - extra
            } else if hasBadge {
                centeredTitleClipTrailingConstraint?.constant = -34 - extra
            } else if !pageMenuButton.isHidden {
                centeredTitleClipTrailingConstraint?.constant = -34
            } else {
                centeredTitleClipTrailingConstraint?.constant = -10
            }
        }
    }

    // MARK: - Layout & Focus Ring Positioning

    /// Auto Layout resizes this view (sidebar open/close, window zoom) without invalidating its own layout, so the
    /// manually positioned track slots would keep the old width and could overflow into the neighbouring capsules.
    override func setFrameSize(_ newSize: NSSize) {
        let widthChanged = abs(newSize.width - frame.width) > 0.5
        super.setFrameSize(newSize)
        if widthChanged { needsLayout = true }
    }

    override func setFrameOrigin(_ newOrigin: NSPoint) {
        let originChanged = abs(newOrigin.x - frame.origin.x) > 0.5
        super.setFrameOrigin(newOrigin)
        if originChanged { needsLayout = true }
    }

    private func computeTrackFrame(width targetW: CGFloat, centerOffset: CGFloat) -> NSRect {
        let avail = bounds.width > 1.0 ? floor(bounds.width) : targetW
        let clampedW = max(1.0, min(avail, targetW))
        let rawMinX = (avail - clampedW) * 0.5 + centerOffset
        let clampedMinX = round(max(0.0, min(avail - clampedW, rawMinX)))
        return NSRect(x: clampedMinX, y: 0, width: clampedW, height: SafariMetrics.tabPillHeight)
    }

    func animateNextWidthChange(duration: TimeInterval, timingFunction: CAMediaTimingFunction?) {
        pendingWidthAnimation = (duration, timingFunction)
        // Only for the layout pass the caller is about to run.
        DispatchQueue.main.async { [weak self] in self?.pendingWidthAnimation = nil }
    }

    override func layout() {
        super.layout()
        if suppressNextBoundsLayout || externalAnimationCount > 0 {
            syncProgressBarWidthIfNeeded()
            notifyActivePillRectIfNeeded()
            return
        }
        let frameChanged = abs(frame.origin.x - lastLayoutFrame.origin.x) > 0.5
            || abs(frame.width - lastLayoutFrame.width) > 0.5
        // While a tab-bar track/slot animation is running at the SAME frame, don't disturb slot animators.
        // If our frame actually changed (e.g. back/forward capsule toggled or window resized), we must update!
        if activeLayoutAnimationCount > 0 && !frameChanged {
            syncProgressBarWidthIfNeeded()
            notifyActivePillRectIfNeeded()
            return
        }
        let targetW = computeFillWidth()
        let widthAnimation = (hasLaidOutOnce && frameChanged) ? pendingWidthAnimation : nil
        pendingWidthAnimation = nil
        lastLayoutFrame = frame
        currentTrackTargetWidth = targetW
        let slotCount = displayedItems.count + (externalDropPlaceholder != nil ? 1 : 0)
        let centerOffset = computeTrackCenterOffset(slotCount: slotCount, trackWidth: targetW)
        let targetFrame = computeTrackFrame(width: targetW, centerOffset: centerOffset)
        if let widthAnimation {
            layoutSlots(
                animated: true,
                targetTrackFrame: targetFrame,
                targetTrackWidth: targetW,
                duration: widthAnimation.duration,
                timingFunction: widthAnimation.timingFunction ?? CAMediaTimingFunction(controlPoints: 0.20, 1.0, 0.32, 1.0)
            )
            syncProgressBarWidthIfNeeded()
            notifyActivePillRectIfNeeded()
            return
        }
        if abs(trackHostView.frame.origin.x - targetFrame.origin.x) > 0.5
            || abs(trackHostView.frame.width - targetFrame.width) > 0.5
            || abs(trackHostView.frame.height - targetFrame.height) > 0.5 {
            trackHostView.frame = targetFrame
        }
        trackHostView.layoutSubtreeIfNeeded()
        layoutSlots(animated: false)
        syncProgressBarWidthIfNeeded()
        notifyActivePillRectIfNeeded()
    }

    private func notifyActivePillRectIfNeeded() {
        guard activePillSurfaceView.window != nil else { return }
        let rect = activePillSurfaceView.convert(activePillSurfaceView.bounds, to: nil)
        if abs(rect.midX - lastReportedPillRectInWindow.midX) > 0.5 || abs(rect.width - lastReportedPillRectInWindow.width) > 0.5 {
            lastReportedPillRectInWindow = rect
            onActivePillLayoutChanged?()
        }
    }

    private func updateEditingIcon(for text: String) {
        let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
        let isURLContext = !trimmed.isEmpty && (
            trimmed.hasPrefix("http://") ||
            trimmed.hasPrefix("https://") ||
            trimmed.hasPrefix("chrome-extension://") ||
            (!activeURLString.isEmpty && trimmed == activeURLString)
        )
        let showCloseButton = isActivePillHovered && items.count > 1
        let isStandalone = singleAddressOnlyMode
        let showStandalonePageMenu = isStandalone && !(activeIsStartPage || isTabOverviewActive)
        let baseAddrLeading: CGFloat = showStandalonePageMenu ? 54.0 : 32.0
        if isURLContext {
            if let fav = activeFavicon {
                editingIconView.image = fav
                editingIconView.contentTintColor = nil
            } else {
                editingIconView.image = AssetLoader.shared.symbol(named: "globe", pointSize: 15.0, weight: .regular)
                editingIconView.contentTintColor = placeholderSecondaryInk()
            }
            editingIconView.isHidden = !isEditingAddress || showCloseButton
            addressTextFieldLeadingConstraint?.constant = baseAddrLeading
        } else {
            editingIconView.image = AssetLoader.shared.symbol(named: "magnifyingglass", pointSize: 13.5, weight: .medium)
            editingIconView.contentTintColor = placeholderSecondaryInk()
            editingIconView.isHidden = !isEditingAddress || showCloseButton
            addressTextFieldLeadingConstraint?.constant = baseAddrLeading
        }
    }

    func editableURLString(for url: URL?) -> String {
        guard let url, url.scheme != "safarium" else { return "" }
        var raw = url.absoluteString
        if url.path == "/" && url.query == nil && url.fragment == nil && raw.hasSuffix("/") {
            raw.removeLast()
        }
        return raw
    }

    func focusRingGeometry(forPillFrame f: NSRect) -> (rect: NSRect, lineWidth: CGFloat) {
        let isSingleSlot = (displayedItems.count <= 1 && externalDropPlaceholder == nil)
        if isSingleSlot && trackBgView.bounds.width > 10 {
            // Single-tab Safari 27: 3.4pt stroke centered at 1.7pt spans 0.0..3.4pt — replaces outer gray groove cleanly with zero double-border gap
            return (trackBgView.bounds.insetBy(dx: 1.7, dy: 1.7), 3.4)
        }
        return (f.insetBy(dx: -0.75, dy: -0.75), 3.1)
    }

    /// Holds the active tab's blue focus ring hidden while an external toolbar/sidebar animation runs.
    func beginExternalAnimation() {
        externalAnimationCount += 1
        beginFocusRingDeferral()
    }

    /// Releases an external animation hold and animates the focus ring onto the settled active pill if focused.
    func endExternalAnimation() {
        externalAnimationCount = max(0, externalAnimationCount - 1)
        endFocusRingDeferral()
    }

    var isDeferringFocusRingForTesting: Bool { isDeferringFocusRing }
    var focusRingModelOpacityForTesting: Float { focusRingOverlay.modelOpacityForTesting }
    var focusRingScheduledDelayForTesting: CFTimeInterval? { focusRingOverlay.scheduledAnimationDelayForTesting }
    var hasActiveFocusRingAnimationForTesting: Bool { focusRingOverlay.hasActiveAnimationForTesting }

    private func beginFocusRingDeferral() {
        activeLayoutAnimationCount += 1
        if isEditingAddress {
            pendingAnimatedFocusRing = true
        }
        let pillFrame = lastActiveTargetFrame.width > 10 ? lastActiveTargetFrame : activePillSurfaceView.frame
        let geom = focusRingGeometry(forPillFrame: pillFrame)
        focusRingOverlay.setFocusRing(frame: geom.rect, lineWidth: geom.lineWidth, visible: false, animated: false)
    }

    private func endFocusRingDeferral() {
        activeLayoutAnimationCount = max(0, activeLayoutAnimationCount - 1)
        guard activeLayoutAnimationCount == 0 else { return }
        // layout() skips its work while an animation hold is active (e.g. the sidebar slide), so catch up on any
        // width change that arrived during the hold BEFORE flushing the deferred focus ring animation.
        if hasLaidOutOnce,
           (abs(frame.origin.x - lastLayoutFrame.origin.x) > 0.5 || abs(frame.width - lastLayoutFrame.width) > 0.5) {
            needsLayout = true
            layoutSubtreeIfNeeded()
        }
        flushDeferredFocusRingIfReady()
    }

    private func flushDeferredFocusRingIfReady() {
        guard !isDeferringFocusRing else { return }
        guard isEditingAddress else {
            pendingAnimatedFocusRing = false
            return
        }
        let shouldAnimate = pendingAnimatedFocusRing
        pendingAnimatedFocusRing = false
        trackHostView.layoutSubtreeIfNeeded()
        if trackHostView.bounds.width > 10 {
            trackBgView.frame = trackHostView.bounds
            focusRingOverlay.frame = trackHostView.bounds
        }
        let pillFrame = lastActiveTargetFrame.width > 10 ? lastActiveTargetFrame : activePillSurfaceView.frame
        let geom = focusRingGeometry(forPillFrame: pillFrame)
        focusRingOverlay.setFocusRing(
            frame: geom.rect,
            lineWidth: geom.lineWidth,
            visible: true,
            animated: shouldAnimate,
            delay: shouldAnimate ? 0.12 : 0.0
        )
    }

    private func updateActiveFocusRing(forFrame f: NSRect, editing: Bool, animated: Bool, delay: CFTimeInterval = 0.0) {
        let geom = focusRingGeometry(forPillFrame: f)
        if editing && (isDeferringFocusRing || (pendingAnimatedFocusRing && !animated)) {
            pendingAnimatedFocusRing = pendingAnimatedFocusRing || animated
            focusRingOverlay.setFocusRing(frame: geom.rect, lineWidth: geom.lineWidth, visible: false, animated: false)
            return
        }
        if !editing {
            pendingAnimatedFocusRing = false
        }
        focusRingOverlay.setFocusRing(frame: geom.rect, lineWidth: geom.lineWidth, visible: editing, animated: animated, delay: delay)
    }

    // MARK: - Public Updates

    private func cancelTabSwitchOverlays(restoreActiveContent: Bool = true) {
        tabSwitchTransitionToken &+= 1
        pendingTabSwitchPlan = nil
        if !transientTabSwitchViews.isEmpty {
            for v in transientTabSwitchViews {
                v.layer?.removeAllAnimations()
                v.removeFromSuperview()
            }
            transientTabSwitchViews.removeAll()
        }
        if !transientSeparatorViews.isEmpty {
            for s in transientSeparatorViews {
                s.layer?.removeAllAnimations()
                s.removeFromSuperview()
            }
            transientSeparatorViews.removeAll()
        }
        for v in inactiveTabViews {
            v.layer?.zPosition = 5
        }
        activePillGlassHost.layer?.removeAnimation(forKey: "activePillGlideSoftness")
        activePillGlassHost.layer?.opacity = 1.0
        if restoreActiveContent && isTabSwitchContentCrossfading {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            centeredTitleClipView.layer?.removeAllAnimations()
            pageMenuButton.layer?.removeAllAnimations()
            centeredTitleClipView.alphaValue = 1.0
            pageMenuButton.alphaValue = 1.0
            CATransaction.commit()
            isTabSwitchContentCrossfading = false
            if isActivePillHovered {
                let wasHidden = [activeCloseButton, hoverReloadButton].filter(\.isHidden)
                updateActiveHoverControls()
                for button in wasHidden where !button.isHidden && !MotionPreference.reduced {
                    guard let layer = button.layer else { continue }
                    let fade = CABasicAnimation(keyPath: "opacity")
                    fade.preferFullRefreshRate()
                    fade.fromValue = 0.0
                    fade.toValue = 1.0
                    fade.duration = SafariMetrics.activeHoverFaviconFadeInDuration
                    fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
                    layer.add(fade, forKey: "tabSwitchHoverControlsIn")
                }
            }
        }
    }

    func update(
        items newItems: [TabPresentationItem],
        animated: Bool? = nil,
        synchronizedDuration: TimeInterval? = nil,
        synchronizedTimingFunction: CAMediaTimingFunction? = nil
    ) {
        guard compactDraggingTabId == nil else { return }
        // Capture lightweight metadata of the closing/departing active tab BEFORE overwriting `items` so we can
        // animate transparent content overlays directly over the live glass track with zero text dragging.
        let prevActiveIDForClose = activeTabID
        let nextActiveIDForSwitch = newItems.first(where: { $0.isActive })?.id
        let isSwitchingAway = !prevActiveIDForClose.isEmpty && nextActiveIDForSwitch != prevActiveIDForClose
        let departingActiveSnapshot: TabSwitchContentSnapshot? = isSwitchingAway
            ? TabSwitchContentSnapshot(
                tabID: prevActiveIDForClose,
                domainText: activeDisplayLabel.stringValue,
                lineBreakMode: activeDisplayLabel.lineBreakMode,
                textColor: activeDisplayLabel.textColor ?? theme.primaryInkColor,
                iconImage: centeredFaviconView.image,
                iconTint: centeredFaviconView.contentTintColor,
                showsPageMenu: !pageMenuButton.isHidden && !activeIsStartPage && !isTabOverviewActive,
                pageMenuTint: pageMenuButton.contentTintColor ?? theme.secondaryInkColor
            )
            : nil
        let closingActiveTab = isSwitchingAway
            && !newItems.contains(where: { $0.id == prevActiveIDForClose })
        let closingActiveItem: TabPresentationItem? = closingActiveTab
            ? items.first(where: { $0.id == prevActiveIDForClose })
            : nil
        let prevActiveWasSelected = items.first(where: { $0.isActive })?.isSelected ?? false
        self.items = newItems
        let nextActiveIsSelected = newItems.first(where: { $0.isActive })?.isSelected ?? false
        if prevActiveWasSelected != nextActiveIsSelected {
            applyAppearanceToSubviews(animated: false)
        }

        if let active = items.first(where: { $0.isActive }) {
            activeTabID = active.id
            activeIsStartPage = (active.url == nil || active.url?.scheme == "safarium")
            activeURLString = activeIsStartPage ? "" : editableURLString(for: active.url)
            activeIsLoading = active.isLoading
            activeAudioState = active.audio

            if isTabOverviewActive {
                activeDisplayLabel.stringValue = "Search or enter website name"
                activeDisplayLabel.lineBreakMode = .byTruncatingTail
                if !isEditingAddress {
                    addressTextField.stringValue = ""
                }
                activeFavicon = nil
                centeredFaviconView.image = AssetLoader.shared.symbol(
                    named: "magnifyingglass",
                    pointSize: 13.5,
                    weight: .medium
                )
                centeredFaviconView.contentTintColor = placeholderSecondaryInk()
                centeredFaviconBadge.layer?.backgroundColor = NSColor.clear.cgColor
                if isEditingAddress {
                    updateEditingIcon(for: addressTextField.stringValue)
                }
                updateActiveHoverControls()
                updateProgress(1.0, isLoading: false, urlString: "", tabID: active.id)
            } else {
                if active.url?.scheme == "chrome-extension" && !active.title.isEmpty {
                    activeDisplayLabel.stringValue = active.title
                } else {
                    activeDisplayLabel.stringValue = URLInputNormalizer.displayDomain(for: active.url)
                }
                activeDisplayLabel.lineBreakMode = activeIsStartPage ? .byTruncatingTail : .byTruncatingMiddle

                if !isEditingAddress {
                    addressTextField.stringValue = activeURLString
                }

                if let fav = active.favicon, !activeIsStartPage {
                    activeFavicon = fav
                    centeredFaviconView.image = fav
                    centeredFaviconView.contentTintColor = nil
                    centeredFaviconBadge.layer?.backgroundColor = NSColor.clear.cgColor
                } else {
                    activeFavicon = nil
                    centeredFaviconView.image = AssetLoader.shared.symbol(
                        named: activeIsStartPage ? "magnifyingglass" : "globe",
                        pointSize: activeIsStartPage ? 13.5 : 14.5,
                        weight: .medium
                    )
                    centeredFaviconView.contentTintColor = placeholderSecondaryInk()
                    centeredFaviconBadge.layer?.backgroundColor = NSColor.clear.cgColor
                }
                if isEditingAddress {
                    updateEditingIcon(for: addressTextField.stringValue)
                }

                updateActiveHoverControls()
                updateProgress(
                    active.progress,
                    isLoading: active.isLoading && !activeIsStartPage,
                    urlString: activeURLString,
                    tabID: active.id
                )
            }
        } else {
            activeTabID = ""
            activeIsStartPage = true
            activeURLString = ""
            activeIsLoading = false
        }

        rebuildAndLayout(
            forceAnimated: animated,
            closingActiveItem: closingActiveItem,
            departingActiveSnapshot: departingActiveSnapshot,
            synchronizedDuration: synchronizedDuration,
            synchronizedTimingFunction: synchronizedTimingFunction
        )
        applyAppearanceToSubviews(animated: hasLaidOutOnce)
        syncProgressBarWidthIfNeeded()
    }

    func beginImmediateReloadFeedback(forTabID tabID: String) {
        guard !tabID.isEmpty else { return }
        pendingImmediateLoadingTabID = tabID
    }

    /// Lightweight fast-path for high-frequency Chromium `OnLoadingProgressChange` ticks:
    /// updates only the active tab's progress bar without tearing down or relayouting any tab/sidebar views.
    func updateActiveProgress(_ progress: Double, isLoading: Bool, url: URL?, tabID: String) {
        guard tabID == activeTabID else { return }
        let isStart = (url == nil || url?.scheme == "safarium")
        let urlStr = isStart ? "" : editableURLString(for: url)
        updateProgress(progress, isLoading: isLoading && !isStart, urlString: urlStr, tabID: tabID)
        syncProgressBarWidthIfNeeded()
    }

    func apply(theme: AdaptiveChromeTheme, animated: Bool) {
        self.theme = theme
        applyAppearanceToSubviews(animated: animated)
    }

    func focusAddressBar() {
        cancelTabSwitchOverlays(restoreActiveContent: true)
        if isEditingAddress {
            if let editor = addressTextField.currentEditor() {
                editor.selectedRange = NSRange(location: 0, length: (addressTextField.stringValue as NSString).length)
            }
            if !focusRingOverlay.isVisibleState {
                let ringFrame = lastActiveTargetFrame.width > 10 ? lastActiveTargetFrame : activePillSurfaceView.frame
                updateActiveFocusRing(forFrame: ringFrame, editing: true, animated: true, delay: 0.12)
            }
            return
        }
        isFocusingAddressBar = true
        isEditingAddress = true

        // Capture exact resting center geometry BEFORE hiding so icon & domain text start at their exact pixels!
        let iconStartX = centeredFaviconBadge.convert(centeredFaviconBadge.bounds, to: activePillSurfaceView).minX
        let domainStartX = activeDisplayLabel.convert(activeDisplayLabel.bounds, to: activePillSurfaceView).minX
        let restingDomainText = activeDisplayLabel.stringValue

        centeredTitleStack.isHidden = true
        editingIconView.isHidden = false
        addressTextField.isHidden = false
        let initialEditText = isTabOverviewActive ? "" : activeURLString
        lastUserTypedQuery = initialEditText
        isApplyingInlineCompletion = false
        suppressAutoInlineCompletion = false
        addressTextField.stringValue = initialEditText
        updateEditingIcon(for: initialEditText)
        hdrHighlightView.isFocused = true
        updateActiveHoverControls()
        applyAppearanceToSubviews(animated: false)

        activePillSurfaceView.layoutSubtreeIfNeeded()
        window?.makeFirstResponder(addressTextField)
        syncAddressFieldSelectionAppearance()
        if let editor = addressTextField.currentEditor() {
            editor.selectedRange = NSRange(location: 0, length: (addressTextField.stringValue as NSString).length)
        }

        let ringFrame = lastActiveTargetFrame.width > 10 ? lastActiveTargetFrame : activePillSurfaceView.frame
        let reduceMotion = MotionPreference.reduced
        // Exact macOS 27.3 Safari pacing (`08_addr_focus.png`): icon/text glide first, blue focus halo
        // begins tightening at ~190ms and settles over ~180ms. Instant when Reduce Motion is active.
        updateActiveFocusRing(forFrame: ringFrame, editing: true, animated: !reduceMotion, delay: reduceMotion ? 0.0 : 0.19)

        let smoothEase = SafariMetrics.tabReflowTimingFunction()

        // 1. Globe / favicon glides smoothly from its centered badge X to the left edge anchor
        let iconDeltaX = max(0, iconStartX - editingIconView.frame.minX)
        if !reduceMotion && !editingIconView.isHidden && iconDeltaX > 3 {
            let iconGlide = CABasicAnimation(keyPath: "transform.translation.x")
            iconGlide.preferFullRefreshRate()
            iconGlide.fromValue = iconDeltaX
            iconGlide.toValue = 0.0
            iconGlide.duration = 0.24
            iconGlide.timingFunction = smoothEase
            editingIconView.layer?.add(iconGlide, forKey: "focusGlide")
        }

        // 2. Full URL + selection highlight glides smoothly left starting with domain aligned at its resting X
        var revealedPrefixWidth: CGFloat = 0.0
        if !activeIsStartPage, !activeURLString.isEmpty, !restingDomainText.isEmpty,
           let range = activeURLString.range(of: restingDomainText, options: .caseInsensitive) {
            let prefix = String(activeURLString[..<range.lowerBound])
            if !prefix.isEmpty {
                let font = addressTextField.font ?? NSFont.systemFont(ofSize: 13.0, weight: .regular)
                revealedPrefixWidth = (prefix as NSString).size(withAttributes: [.font: font]).width
            }
        }
        let fullTextTravel = max(0, domainStartX - addressTextField.frame.minX)
        let rawTextDeltaX = fullTextTravel - revealedPrefixWidth
        let textDeltaX = fullTextTravel > 3 ? max(min(fullTextTravel, 28.0), rawTextDeltaX) : 0.0
        if !reduceMotion && textDeltaX > 3 {
            let textGlide = CABasicAnimation(keyPath: "transform.translation.x")
            textGlide.preferFullRefreshRate()
            textGlide.fromValue = textDeltaX
            textGlide.toValue = 0.0
            textGlide.duration = 0.25
            textGlide.timingFunction = smoothEase
            addressTextField.layer?.add(textGlide, forKey: "focusGlide")

            let textFade = CABasicAnimation(keyPath: "opacity")
            textFade.preferFullRefreshRate()
            textFade.fromValue = 0.25
            textFade.toValue = 1.0
            textFade.duration = 0.16
            textFade.timingFunction = CAMediaTimingFunction(name: .easeOut)
            addressTextField.layer?.add(textFade, forKey: "focusFade")
        }

        isFocusingAddressBar = false
        onAddressFocusChanged?(true)
    }

    func endAddressEditing(restoreURL: Bool = true) {
        guard isEditingAddress else { return }
        let startIconX = editingIconView.frame.minX
        isEditingAddress = false
        lastUserTypedQuery = ""
        isApplyingInlineCompletion = false
        suppressAutoInlineCompletion = false
        if restoreURL {
            addressTextField.stringValue = activeURLString
        }
        addressTextField.isHidden = true
        editingIconView.isHidden = true
        centeredTitleStack.isHidden = false
        hdrHighlightView.isFocused = false
        updateActiveHoverControls()
        applyAppearanceToSubviews(animated: false)

        activePillSurfaceView.layoutSubtreeIfNeeded()
        let ringFrame = lastActiveTargetFrame.width > 10 ? lastActiveTargetFrame : activePillSurfaceView.frame
        let reduceMotion = MotionPreference.reduced
        updateActiveFocusRing(forFrame: ringFrame, editing: false, animated: !reduceMotion)

        let deltaX = startIconX - centeredTitleStack.frame.minX
        if !reduceMotion && abs(deltaX) > 4 {
            let glideBack = CABasicAnimation(keyPath: "transform.translation.x")
            glideBack.preferFullRefreshRate()
            glideBack.fromValue = deltaX
            glideBack.toValue = 0.0
            glideBack.duration = 0.20
            glideBack.timingFunction = SafariMetrics.tabReflowTimingFunction()
            centeredTitleStack.layer?.add(glideBack, forKey: "unfocusGlide")
        }
        onAddressFocusChanged?(false)
    }

    // MARK: - Exact Safari 27.3 Responsive Track Sizing & Critically Damped Spring Layout Engine

    var effectiveSlotCount: Int {
        max(1, displayedItems.count + (externalDropPlaceholder != nil ? 1 : 0))
    }

    private func effectiveContentPaneWidth() -> CGFloat {
        let parentW = (superview?.bounds.width ?? 0) > 40 ? superview!.bounds.width : SafariMetrics.defaultWindowWidth
        if isSidebarOpen {
            // If parent hasn't narrowed yet (mid-GPU sidebar flight or unit-test fixture), subtract sidebar width.
            if let winW = window?.frame.width, winW > 40, parentW >= winW - 1.0 {
                return max(320.0, parentW - SafariMetrics.sidebarDefaultWidth)
            }
            if window == nil && parentW >= 1150.0 {
                return max(320.0, parentW - SafariMetrics.sidebarDefaultWidth)
            }
        }
        return parentW
    }

    /// Exact Safari 27.3 `fillWidth()`:
    /// - Compact mode: natural tab width scales linearly with content pane width (`max(280, round(contentW * 290/1200))`),
    ///   with `36 pt` inactive pinned tabs, `4 pt` pinned-to-normal gap, and `1 pt` inter-tab gaps. NEVER expands on focus!
    /// - Separate / Vertical (`singleAddressOnlyMode`): wide centered address pill scaling with content width (`280..540 pt`).
    func computeFillWidth(forSlotCount slotCount: Int? = nil) -> CGFloat {
        let contentW = effectiveContentPaneWidth()
        let singleW = SafariMetrics.compactNaturalTabWidth(forContentWidth: contentW)
        // Never wider than the bar itself: the track constraint no longer forces the window to grow, so a floor
        // above the real width made the manually laid-out slots spill into the right-hand capsule.
        let avail = bounds.width > 40 ? floor(bounds.width) : max(singleW, 760.0)
        if isDistractionControlActive {
            return min(avail, 428.0)
        }
        if singleAddressOnlyMode {
            return SafariMetrics.standaloneAddressBarWidth(forContentWidth: contentW, availableWidth: avail)
        }
        let visible = displayedItems
        let inactivePinnedCount = visible.filter { $0.isPinned && !$0.isActive }.count
        let totalCount = max(1, slotCount ?? effectiveSlotCount)
        let fullSizeCount = max(1, totalCount - inactivePinnedCount)
        let pinnedGap: CGFloat = (inactivePinnedCount > 0 && fullSizeCount > 0) ? SafariMetrics.pinnedGroupGap : 0.0
        let interGaps: CGFloat = CGFloat(max(0, fullSizeCount - 1)) * SafariMetrics.tabPillSpacing

        // Safari hover-locked mouse-close width (`06_close_inactive.png`): keep surviving tabs at their
        // pre-close widths while pointer stays inside the tab bar so the next `×` lands directly under the cursor.
        if let lockedReg = hoverLockedRegularSlotWidth, totalCount >= 2 {
            let lockedAct = hoverLockedActiveSlotWidth ?? lockedReg
            let lockedInactiveCount = max(0, fullSizeCount - 1)
            let lockedW = CGFloat(inactivePinnedCount) * 36.0 + pinnedGap
                + lockedAct + CGFloat(lockedInactiveCount) * lockedReg + interGaps
            return min(avail, max(singleW, lockedW))
        }

        let natural = CGFloat(inactivePinnedCount) * 36.0 + pinnedGap + CGFloat(fullSizeCount) * singleW + interGaps
        return min(avail, natural)
    }

    /// True horizontal centering (1:1 Safari): aligns the tab track to the content pane's exact
    /// center (`superview.bounds.midX`) for any tab count whose natural width is narrower than
    /// `tabAddressBar`'s bounds, while staying clamped inside `tabAddressBar` so it never collides
    /// with left/right capsules.
    func computeTrackCenterOffset(slotCount: Int, trackWidth: CGFloat) -> CGFloat {
        guard let parent = superview, parent.bounds.width > 40, bounds.width > 40 else { return 0.0 }
        let desiredOffset = round(parent.bounds.midX - frame.midX)
        let maxHalfTravel = max(0.0, floor((bounds.width - trackWidth) * 0.5))
        return max(-maxHalfTravel, min(maxHalfTravel, desiredOffset))
    }

    private func rebuildAndLayout(
        forceAnimated: Bool? = nil,
        closingActiveItem: TabPresentationItem? = nil,
        departingActiveSnapshot: TabSwitchContentSnapshot? = nil,
        synchronizedDuration: TimeInterval? = nil,
        synchronizedTimingFunction: CAMediaTimingFunction? = nil
    ) {
        // Capture live on-screen presentation frames BEFORE tearing down any in-flight switch overlays so
        // rapid Cmd+1..9 or repeated clicks retarget smoothly from mid-flight geometry without jumping.
        let liveActivePillFrame = activePillSurfaceView.layer?.presentation()?.frame ?? activePillSurfaceView.frame

        // Reuse inactive tab views by ID so slots smoothly slide & resize (SafariumTabBarView.swift:919–998)
        var reusable: [String: CompactInactiveTabView] = [:]
        for v in inactiveTabViews { reusable[v.tabID] = v }
        inactiveTabViews.removeAll()
        let livePromotedSlotFrame: NSRect? = reusable[activeTabID].map { $0.layer?.presentation()?.frame ?? $0.frame }

        let frameChangedSinceLastLayout = hasLaidOutOnce
            && (abs(frame.origin.x - lastLayoutFrame.origin.x) > 0.5
                || abs(frame.width - lastLayoutFrame.width) > 0.5)
        lastLayoutFrame = frame
        let syncAnimatingFrame = (synchronizedDuration != nil) && frameChangedSinceLastLayout && (window?.isVisible == true) && bounds.width > 1.0

        let visible = displayedItems
        let totalSlots = effectiveSlotCount
        let prevSlotCount = lastAnimatedSlotCount
        lastAnimatedSlotCount = totalSlots
        let isClosingTab = prevSlotCount > 0 && totalSlots < prevSlotCount
        if !isClosingTab || totalSlots <= 1 {
            // Opening a tab, resizing, or collapsing to 1 tab immediately releases any hover-close width lock.
            hoverLockedRegularSlotWidth = nil
            hoverLockedActiveSlotWidth = nil
            hoverLockedTrackMinX = nil
            pendingMouseCloseLock = false
        } else if pendingMouseCloseLock {
            pendingMouseCloseLock = false
        }
        let reduceMotion = MotionPreference.reduced
        let baseDuration: TimeInterval = reduceMotion ? 0.0 : SafariMetrics.tabReflowDuration
        let targetW = computeFillWidth(forSlotCount: totalSlots)
        let targetCenterX = computeTrackCenterOffset(slotCount: totalSlots, trackWidth: targetW)

        let phSig = externalDropPlaceholder.map { "\($0.tabID)@\($0.index)" } ?? ""
        let pinnedSig = visible.map { $0.isPinned ? ($0.isActive ? "PA" : "P") : "N" }.joined()
        let structureSig = visible.map(\.id).joined(separator: ",") + "|p=\(pinnedSig)|h=\(hiddenDraggedTabID ?? "")|ph=\(phSig)|\(isSidebarOpen)|dc=\(isDistractionControlActive)"
        let structureChanged = (structureSig != lastStructureSig)
        lastStructureSig = structureSig
        let defaultAnimate = !reduceMotion && (window?.isVisible == true) && bounds.width > 1.0 && !(window?.inLiveResize ?? true) && hasLaidOutOnce && (structureChanged || syncAnimatingFrame)
        let shouldAnimate = reduceMotion ? false : (forceAnimated ?? defaultAnimate)

        let prevActiveID = lastActiveTabID
        let activeChanged = (activeTabID != prevActiveID)
        let prevActiveWasClosed = !visible.contains(where: { $0.id == prevActiveID }) && !prevActiveID.isEmpty && prevActiveID != activeTabID

        // Never kill an in-flight tab open/close/reorder/switch animation when a metadata refresh
        // (title/favicon/progress) arrives with the exact same tab structure and same active tab.
        // During an active tab-switch crossfade, tolerate minor concurrent toolbar settle frames too so
        // the 250ms glide finishes smoothly instead of snapping content early at ~70ms.
        let ignoreFrameJitterDuringSwitch = isTabSwitchContentCrossfading && !syncAnimatingFrame
        if !structureChanged && !activeChanged && (!frameChangedSinceLastLayout || ignoreFrameJitterDuringSwitch) && forceAnimated != true && activeLayoutAnimationCount > 0 {
            for tab in visible where !tab.isActive {
                if let existing = reusable.removeValue(forKey: tab.id) {
                    existing.configure(title: tab.title, url: tab.url, favicon: tab.favicon, isLoading: tab.isLoading, progress: tab.progress, totalCount: totalSlots, isPinned: tab.isPinned, audio: tab.audio, isSelected: tab.isSelected, theme: theme)
                    inactiveTabViews.append(existing)
                }
            }
            for (_, leftover) in reusable { inactiveTabViews.append(leftover) }
            lastActiveTabID = activeTabID
            return
        }

        // Now safe to clear any previous tab-switch overlays before starting the new transition/layout.
        cancelTabSwitchOverlays(restoreActiveContent: true)

        let prevActiveFrame = liveActivePillFrame
        var targetTrackFrame = computeTrackFrame(width: targetW, centerOffset: targetCenterX)
        if let lockedMinX = hoverLockedTrackMinX, hoverLockedRegularSlotWidth != nil {
            let clampedX = round(max(0.0, min(max(0.0, bounds.width - targetTrackFrame.width), lockedMinX)))
            targetTrackFrame.origin.x = clampedX
        }
        currentTrackTargetWidth = targetTrackFrame.width

        // Unified Glide on tab switch (plain A -> B or pinned <-> normal switch):
        // glides the elevated glass pill smoothly behind anchored per-tab content with in-place cross-dissolve.
        let isPlainTabSwitch = activeChanged && !prevActiveWasClosed && !structureChanged
        let sameTabSet = (totalSlots == prevSlotCount) && !prevActiveID.isEmpty
            && visible.allSatisfy { $0.id == prevActiveID || reusable[$0.id] != nil }
        let isPinnedActiveSwitch = activeChanged && !prevActiveWasClosed && structureChanged && sameTabSet
        let canAnimateTabSwitch = !reduceMotion
            && (window?.isVisible == true)
            && bounds.width > 1.0
            && !(window?.inLiveResize ?? true)
            && hasLaidOutOnce
            && !isTabOverviewActive
            && !singleAddressOnlyMode
            && compactDraggingTabId == nil
            && !isEditingAddress
            && visible.count >= 2
        let shouldAnimateActiveSwitch = (isPlainTabSwitch || isPinnedActiveSwitch) && canAnimateTabSwitch && (forceAnimated != false)
        let effectiveShouldAnimate = shouldAnimateActiveSwitch ? true : shouldAnimate
        let isOpeningNewActiveTab = effectiveShouldAnimate && activeChanged && !prevActiveWasClosed && structureChanged && totalSlots > prevSlotCount

        let layoutDuration: TimeInterval = reduceMotion
            ? 0.0
            : (syncAnimatingFrame
                ? (synchronizedDuration ?? SafariMetrics.tabSwitchTransitionDuration)
                : (shouldAnimateActiveSwitch ? SafariMetrics.tabSwitchTransitionDuration : baseDuration))
        let layoutCurve = (syncAnimatingFrame ? synchronizedTimingFunction : nil)
            ?? SafariMetrics.tabReflowTimingFunction()

        for tab in visible where !tab.isActive {
            if let existing = reusable.removeValue(forKey: tab.id) {
                existing.configure(title: tab.title, url: tab.url, favicon: tab.favicon, isLoading: tab.isLoading, progress: tab.progress, totalCount: totalSlots, isPinned: tab.isPinned, audio: tab.audio, isSelected: tab.isSelected, theme: theme)
                if shouldAnimateActiveSwitch {
                    // Elevate surviving inactive tab labels above the gliding glass pill so they stay crisp.
                    existing.layer?.zPosition = 12
                }
                inactiveTabViews.append(existing)
                continue
            }
            let v = CompactInactiveTabView(tabID: tab.id)
            v.configure(title: tab.title, url: tab.url, favicon: tab.favicon, isLoading: tab.isLoading, progress: tab.progress, totalCount: totalSlots, isPinned: tab.isPinned, audio: tab.audio, isSelected: tab.isSelected, theme: theme)
            let tid = tab.id
            v.onSelect = { [weak self, weak v] in
                if let v { self?.onTabHoverChanged?(tid, v, false) }
                self?.clearHoverCloseLock(relayoutAnimated: false)
                self?.endAddressEditing()
                self?.onSelectTab?(tid)
            }
            v.onClose = { [weak self, weak v] in
                guard let self else { return }
                if let v { self.onTabHoverChanged?(tid, v, false) }
                self.captureHoverCloseLockIfApplicable()
                self.onCloseTab?(tid)
            }
            v.onToggleMute = { [weak self] in self?.onToggleTabMute?(tid) }
            v.onHoverChanged = { [weak self, weak v] hovered in
                guard let self, let v, self.compactDraggingTabId == nil else { return }
                self.onTabHoverChanged?(tid, v, hovered)
            }
            v.onMouseDownTrack = { [weak self, weak v] ev in
                guard let self, let v else { return }
                self.onTabHoverChanged?(tid, v, false)
                self.handleInactiveTabMouseDown(view: v, tabID: tid, event: ev)
            }
            trackHostView.addSubview(v, positioned: .below, relativeTo: activePillSurfaceView)
            if effectiveShouldAnimate && tab.id == prevActiveID && prevActiveFrame.width > 20 {
                // Demoted active tab was already visible on screen: start at its actual slot geometry so it
                // narrows smoothly in place instead of vanishing to width 0 and regrowing.
                let inset = SafariMetrics.tabInnerInset
                let startSlot = NSRect(
                    x: max(0, prevActiveFrame.minX - inset),
                    y: 0,
                    width: prevActiveFrame.width + inset * 2.0,
                    height: SafariMetrics.tabPillHeight
                )
                setFrameNow(v, startSlot)
                if shouldAnimateActiveSwitch {
                    v.layer?.zPosition = 12
                    v.alphaValue = 0.0
                } else {
                    v.alphaValue = 0.65
                }
            } else {
                v.alphaValue = effectiveShouldAnimate ? 0.0 : 1.0
            }
            inactiveTabViews.append(v)
        }

        // Handle promoted previously-inactive tab:
        // - On active-tab CLOSE (`prevActiveWasClosed`): snap active pill onto the surviving tab's former slot
        //   and collapse a transparent ghost of the closed tab into the shrinking edge.
        // - On active-tab SWITCH (`shouldAnimateActiveSwitch`): glide the pure glass active pill smoothly from
        //   the departing tab's live presentation frame while cross-dissolving content cleanly in place!
        let canAnimatePromotedSnap = effectiveShouldAnimate && prevActiveWasClosed && (window?.isVisible == true) && bounds.width > 1.0
        var pendingGhostCollapse: (ghost: NSView, targetFrame: NSRect)?
        if let promoted = reusable.removeValue(forKey: activeTabID) {
            let promotedFrameInTrack = livePromotedSlotFrame ?? promoted.frame

            if shouldAnimateActiveSwitch && prevActiveFrame.width > 10 && promotedFrameInTrack.width > 10 && compactDraggingTabId != activeTabID {
                // Keep the promoted tab's old inactive view alive above the gliding glass pill while it fades out in place.
                setFrameNow(promoted, promotedFrameInTrack)
                promoted.layer?.zPosition = 12
                pendingActiveStartFrame = prevActiveFrame
                pendingActiveFadeInSlide = false
                pendingTabSwitchPlan = TabSwitchAnimationPlan(
                    promotedInactiveView: promoted,
                    promotedStartSlotFrame: promotedFrameInTrack,
                    departingTabID: prevActiveID,
                    departingSnapshot: departingActiveSnapshot,
                    departingStartPillFrame: prevActiveFrame
                )
            } else if canAnimatePromotedSnap && promotedFrameInTrack.width > 10 && compactDraggingTabId != activeTabID {
                let inset = SafariMetrics.tabInnerInset
                let startFrame = NSRect(
                    x: max(inset, promotedFrameInTrack.minX + inset),
                    y: inset,
                    width: max(40.0, promotedFrameInTrack.width - inset * 2.0),
                    height: SafariMetrics.tabPillHeight - inset * 2.0
                )
                // Disable BOTH NSAnimationContext implicit animation (we may be inside SafariWindowController's
                // animated toolbar-chain group!) AND Core Animation actions so activePillSurfaceView truly snaps
                // onto the surviving tab's exact slot before GPU reflow starts.
                NSAnimationContext.beginGrouping()
                NSAnimationContext.current.duration = 0
                NSAnimationContext.current.allowsImplicitAnimation = false
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                activePillSurfaceView.layer?.removeAllAnimations()
                activePillGlassHost.layer?.removeAllAnimations()
                activePillGlassView?.removeAllAnimations()
                activePillSDROutlineView.layer?.removeAllAnimations()
                activePillHoverTintView.layer?.removeAllAnimations()
                for sv in activePillSurfaceView.subviews {
                    sv.layer?.removeAllAnimations()
                }
                activePillSurfaceView.frame = startFrame
                let startCR = startFrame.height * 0.5
                activePillSurfaceView.layer?.cornerRadius = startCR
                activePillSDROutlineView.layer?.cornerRadius = startCR
                activePillHoverTintView.layer?.cornerRadius = startCR
                activePillGlassView?.cornerRadius = startCR
                progressBarHostView.layer?.cornerRadius = startCR
                hdrHighlightView.cornerRadius = startCR
                activePillSurfaceView.layoutSubtreeIfNeeded()
                pendingActiveStartFrame = startFrame
                pendingActiveFadeInSlide = false

                if prevActiveWasClosed && prevActiveFrame.width > 20, let closedItem = closingActiveItem {
                    let closedWasRightOfPromoted = prevActiveFrame.midX > promotedFrameInTrack.midX
                    let hadTabToLeftOfClosed = inactiveTabViews.contains(where: { $0.frame.midX < prevActiveFrame.midX })
                    let targetInset: CGFloat = singleAddressOnlyMode ? 0.0 : inset

                    // Compute exact final frame of the newly active pill in trackHostView coordinates.
                    let targetActiveFrameInTrack: NSRect = {
                        let phIdx = externalDropPlaceholder.map { max(0, min(visible.count, $0.index)) }
                        let inactivePinned = visible.filter { $0.isPinned && !$0.isActive }.count
                        let m = Self.slotMetrics(trackWidth: targetTrackFrame.width, totalSlots: totalSlots, inactivePinnedCount: inactivePinned, hasVisibleActive: true)
                        var x: CGFloat = 0
                        for (i, t) in visible.enumerated() {
                            if let p = phIdx, p == i { x += m.eachOtherW + SafariMetrics.tabPillSpacing }
                            if t.isActive {
                                return NSRect(x: x + targetInset, y: targetInset, width: max(40.0, m.activeW - targetInset * 2.0), height: SafariMetrics.tabPillHeight - targetInset * 2.0)
                            }
                            let stepW = t.isPinned ? m.pinnedW : m.eachOtherW
                            x += stepW + (t.isPinned ? SafariMetrics.pinnedGroupGap : SafariMetrics.tabPillSpacing)
                        }
                        return NSRect(x: targetInset, y: targetInset, width: max(40.0, targetTrackFrame.width - targetInset * 2.0), height: SafariMetrics.tabPillHeight - targetInset * 2.0)
                    }()

                    // Render the closing tab inside a fixed-content clipping host so Auto Layout never
                    // squeezes the title into a lone favicon as the ghost collapses.
                    let startGhostFrame = NSRect(
                        x: max(0.0, prevActiveFrame.minX - inset),
                        y: 0.0,
                        width: prevActiveFrame.width + inset * 2.0,
                        height: SafariMetrics.tabPillHeight
                    )
                    let ghost = CompactInactiveTabView(tabID: closedItem.id)
                    let closedLabel: String
                    if closedItem.url?.scheme == "chrome-extension" && !closedItem.title.isEmpty {
                        closedLabel = closedItem.title
                    } else {
                        closedLabel = URLInputNormalizer.displayDomain(for: closedItem.url)
                    }
                    ghost.configure(
                        title: closedLabel,
                        url: closedItem.url,
                        favicon: closedItem.favicon,
                        isLoading: false,
                        progress: 1.0,
                        totalCount: max(2, prevSlotCount),
                        isPinned: closedItem.isPinned,
                        theme: theme
                    )
                    let ghostClip = NSView(frame: startGhostFrame)
                    ghostClip.wantsLayer = true
                    ghostClip.layer?.masksToBounds = true
                    ghostClip.layer?.cornerRadius = SafariMetrics.tabPillCornerRadius
                    ghostClip.layer?.cornerCurve = .continuous
                    ghostClip.layer?.zPosition = 5
                    ghost.translatesAutoresizingMaskIntoConstraints = true
                    // Anchor to trailing edge when closing rightmost tab so the expanding active pill covers
                    // it cleanly from the left instead of slicing off the label and exposing a clipped favicon.
                    ghost.autoresizingMask = closedWasRightOfPromoted ? [.minXMargin] : []
                    ghost.frame = NSRect(origin: .zero, size: startGhostFrame.size)
                    ghost.layoutSubtreeIfNeeded()
                    ghostClip.addSubview(ghost)
                    activeClosingGhostView = ghost
                    trackHostView.addSubview(ghostClip, positioned: .below, relativeTo: activePillSurfaceView)

                    // Collapse rightmost tab directly into the shrinking right edge of `trackHostView`,
                    // leftmost tab into the left edge (`0`), and middle tab into the seam between neighbors.
                    let collapsedX: CGFloat
                    if closedWasRightOfPromoted {
                        collapsedX = max(targetActiveFrameInTrack.maxX + 2.5, targetTrackFrame.width)
                    } else if !hadTabToLeftOfClosed {
                        collapsedX = 0.0
                    } else {
                        collapsedX = max(0.0, targetActiveFrameInTrack.minX - 2.5)
                    }
                    let collapsedFrame = NSRect(x: collapsedX, y: 0.0, width: 0, height: SafariMetrics.tabPillHeight)
                    pendingGhostCollapse = (ghost: ghostClip, targetFrame: collapsedFrame)
                }

                promoted.removeFromSuperview()
                CATransaction.commit()
                NSAnimationContext.endGrouping()
            } else {
                promoted.removeFromSuperview()
            }
        } else if isOpeningNewActiveTab && (window?.isVisible == true) && bounds.width > 1.0 && compactDraggingTabId != activeTabID {
            // New tab opening: keep the new pill at full target width (zero squashed 64pt stub) and glide + fade
            // it cleanly into its rightmost slot on WindowServer GPU without colliding with the demoted tab.
            pendingActiveStartFrame = nil
            pendingActiveFadeInSlide = true
        } else {
            pendingActiveStartFrame = nil
            pendingActiveFadeInSlide = false
        }
        lastActiveTabID = activeTabID
        lastLayoutFrame = frame

        // Animate trackHostView frame, closing ghost, closing inactive tabs, and surviving slots inside ONE
        // synchronized Core Animation group so the entire tab bar shrinks/centers smoothly at 120fps.
        let trackFrameChanged = abs(trackHostView.frame.origin.x - targetTrackFrame.origin.x) > 0.5
            || abs(trackHostView.frame.width - targetTrackFrame.width) > 0.5
            || abs(trackHostView.frame.height - targetTrackFrame.height) > 0.5
        let animateTrackNow = effectiveShouldAnimate && (window?.isVisible == true) && bounds.width > 1.0
        if trackFrameChanged && !animateTrackNow {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            trackHostView.frame = targetTrackFrame
            CATransaction.commit()
        }

        if let pending = pendingGhostCollapse {
            let ghost = pending.ghost
            let isCollapsingToSingle = (totalSlots <= 1 || singleAddressOnlyMode)
            if let gLayer = ghost.layer {
                let fade = CABasicAnimation(keyPath: "opacity")
                fade.preferFullRefreshRate()
                fade.fromValue = isCollapsingToSingle ? 0.45 : 0.65
                fade.toValue = 0.0
                fade.duration = isCollapsingToSingle ? 0.05 : 0.075
                fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
                fade.fillMode = .forwards
                fade.isRemovedOnCompletion = false
                gLayer.opacity = 0.0
                gLayer.add(fade, forKey: "ghostCloseFade")
            }
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = layoutDuration
                ctx.timingFunction = layoutCurve
                ghost.animator().frame = pending.targetFrame
            }, completionHandler: {
                ghost.removeFromSuperview()
            })
        }

        // Closed inactive tabs collapse inside a fixed-content clipping host so labels never squash into a lone favicon.
        for (goneID, gone) in reusable {
            if effectiveShouldAnimate && goneID != hiddenDraggedTabID {
                let startGoneFrame = gone.frame
                let goneAlpha = Float(gone.alphaValue)
                let isRightmost = startGoneFrame.maxX >= trackHostView.bounds.width - 2.0
                gone.removeFromSuperview()
                let goneClip = NSView(frame: startGoneFrame)
                goneClip.wantsLayer = true
                goneClip.layer?.masksToBounds = true
                goneClip.layer?.cornerRadius = SafariMetrics.tabPillCornerRadius
                goneClip.layer?.cornerCurve = .continuous
                goneClip.layer?.zPosition = 4
                gone.translatesAutoresizingMaskIntoConstraints = true
                gone.autoresizingMask = isRightmost ? [.minXMargin] : []
                gone.frame = NSRect(origin: .zero, size: startGoneFrame.size)
                gone.alphaValue = 1.0
                gone.layoutSubtreeIfNeeded()
                goneClip.addSubview(gone)
                trackHostView.addSubview(goneClip, positioned: .below, relativeTo: activePillSurfaceView)

                let collapseX = isRightmost
                    ? targetTrackFrame.width
                    : min(startGoneFrame.minX, targetTrackFrame.width)
                let collapseFrame = NSRect(x: collapseX, y: startGoneFrame.minY, width: 0, height: startGoneFrame.height)
                if let goneLayer = goneClip.layer {
                    let fade = CABasicAnimation(keyPath: "opacity")
                    fade.preferFullRefreshRate()
                    fade.fromValue = goneAlpha
                    fade.toValue = 0.0
                    fade.duration = (totalSlots <= 1 || singleAddressOnlyMode) ? 0.055 : 0.085
                    fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
                    fade.fillMode = .forwards
                    fade.isRemovedOnCompletion = false
                    goneLayer.opacity = 0.0
                    goneLayer.add(fade, forKey: "inactiveTabCloseFade")
                }
                NSAnimationContext.runAnimationGroup({ ctx in
                    ctx.duration = layoutDuration
                    ctx.timingFunction = layoutCurve
                    goneClip.animator().frame = collapseFrame
                }, completionHandler: {
                    goneClip.removeFromSuperview()
                })
            } else {
                gone.removeFromSuperview()
            }
        }

        layoutSlots(
            animated: effectiveShouldAnimate,
            targetTrackFrame: (trackFrameChanged && animateTrackNow) ? targetTrackFrame : nil,
            targetTrackWidth: targetTrackFrame.width,
            duration: layoutDuration,
            timingFunction: layoutCurve
        )
        hasLaidOutOnce = true
    }

    private func setFrameNow(_ v: NSView, _ f: NSRect) {
        let hasAnims = (v.layer?.animationKeys()?.isEmpty == false)
        if !hasAnims {
            if abs(v.frame.origin.x - f.origin.x) > 0.05
                || abs(v.frame.origin.y - f.origin.y) > 0.05
                || abs(v.frame.width - f.width) > 0.05
                || abs(v.frame.height - f.height) > 0.05 {
                v.frame = f
            }
            return
        }
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0
            ctx.allowsImplicitAnimation = false
            v.animator().frame = f
        }
        v.frame = f
    }

    private func captureHoverCloseLockIfApplicable() {
        let visible = displayedItems
        guard !singleAddressOnlyMode, visible.count >= 3 else { return }
        let inactivePinned = visible.filter { $0.isPinned && !$0.isActive }.count
        let m = Self.slotMetrics(
            trackWidth: trackHostView.frame.width,
            totalSlots: visible.count,
            inactivePinnedCount: inactivePinned,
            hasVisibleActive: visible.contains(where: { $0.isActive })
        )
        if hoverLockedRegularSlotWidth == nil && m.eachOtherW > 20 {
            hoverLockedRegularSlotWidth = m.eachOtherW
            hoverLockedActiveSlotWidth = m.activeW > 20 ? m.activeW : m.eachOtherW
            hoverLockedTrackMinX = trackHostView.frame.minX
        }
        pendingMouseCloseLock = true
    }

    /// Animates the track and all tab slots smoothly to match an open/closed sidebar content width
    /// during the 120Hz sidebar slide, eliminating any overlap into right capsules or end-of-slide snap.
    func animateForSidebarTransition(targetBarFrameInToolbar: NSRect, targetToolbarWidth: CGFloat, duration: TimeInterval, timingFunction: CAMediaTimingFunction) {
        let visible = displayedItems
        let totalSlots = max(1, effectiveSlotCount)
        let inactivePinned = visible.filter { $0.isPinned && !$0.isActive }.count
        let fullSizeCount = max(1, totalSlots - inactivePinned)
        let singleW = SafariMetrics.compactNaturalTabWidth(forContentWidth: targetToolbarWidth)
        let avail = max(1.0, floor(targetBarFrameInToolbar.width))
        let targetW: CGFloat
        if singleAddressOnlyMode {
            targetW = SafariMetrics.standaloneAddressBarWidth(forContentWidth: targetToolbarWidth, availableWidth: avail)
        } else {
            let pinnedGap: CGFloat = (inactivePinned > 0 && fullSizeCount > 0) ? SafariMetrics.pinnedGroupGap : 0.0
            let interGaps: CGFloat = CGFloat(max(0, fullSizeCount - 1)) * SafariMetrics.tabPillSpacing
            let natural = CGFloat(inactivePinned) * 36.0 + pinnedGap + CGFloat(fullSizeCount) * singleW + interGaps
            targetW = min(avail, natural)
        }
        let desiredOffset = round(targetToolbarWidth * 0.5 - targetBarFrameInToolbar.midX)
        let maxHalfTravel = max(0.0, floor((avail - targetW) * 0.5))
        let centerOffset = max(-maxHalfTravel, min(maxHalfTravel, desiredOffset))
        let rawMinX = (avail - targetW) * 0.5 + centerOffset
        let localXInTargetBar = round(max(0.0, min(avail - targetW, rawMinX)))
        // Convert target track X into current `self` local coordinates (keeping trackHostView aligned to final screen X!)
        let targetScreenX = targetBarFrameInToolbar.minX + localXInTargetBar
        let currentOriginX = frame.minX
        let targetTrackInCurrentLocal = NSRect(
            x: round(targetScreenX - currentOriginX),
            y: 0.0,
            width: targetW,
            height: SafariMetrics.tabPillHeight
        )
        layoutSlots(
            animated: !MotionPreference.reduced && duration > 0.001,
            targetTrackFrame: targetTrackInCurrentLocal,
            targetTrackWidth: targetW,
            duration: duration,
            timingFunction: timingFunction
        )
    }

    private func layoutSlots(
        animated: Bool,
        targetTrackFrame: NSRect? = nil,
        targetTrackWidth: CGFloat? = nil,
        duration: TimeInterval = SafariMetrics.tabReflowDuration,
        timingFunction: CAMediaTimingFunction = SafariMetrics.tabReflowTimingFunction()
    ) {
        let canAnimate = animated && !MotionPreference.reduced && (window?.isVisible == true) && bounds.width > 1.0
        let w = targetTrackWidth ?? (currentTrackTargetWidth > 10 ? currentTrackTargetWidth : max(310, bounds.width))
        let h: CGFloat = SafariMetrics.tabPillHeight
        let trackRect = NSRect(x: 0, y: 0, width: w, height: h)
        if !canAnimate {
            trackBgView.frame = trackRect
        }
        focusRingOverlay.frame = trackRect

        var usedSeparatorKeys = Set<String>()
        lastExternalPlaceholderSlotRectInTrack = .zero

        let visible = displayedItems
        let phIndex: Int? = externalDropPlaceholder.map { max(0, min(visible.count, $0.index)) }
        let totalSlots = visible.count + (phIndex != nil ? 1 : 0)

        let activeIsHidden = (hiddenDraggedTabID == activeTabID) || !visible.contains(where: { $0.isActive })
        activePillSurfaceView.isHidden = activeIsHidden && !visible.isEmpty

        // Exact macOS 27.3 Safari active pill inset: 0 pt (full 36 pt glass pill) ONLY for Separate/Vertical standalone address bar;
        // 3.0 pt inset (30 pt inner pill, r=15) inside the visible 36 pt recessed outer track for ALL Compact mode tab counts (1..N tabs)!
        let isSingleFullHeightPill = singleAddressOnlyMode
        let innerInset: CGFloat = isSingleFullHeightPill ? 0.0 : SafariMetrics.tabInnerInset
        let targetTrackVisible = !isSingleFullHeightPill
        if targetTrackVisible {
            trackBgView.layer?.removeAnimation(forKey: "trackBgCollapseFade")
            trackBgView.isHidden = false
            trackBgView.alphaValue = 1.0
        } else if !canAnimate {
            trackBgView.layer?.removeAnimation(forKey: "trackBgCollapseFade")
            trackBgView.isHidden = true
            trackBgView.alphaValue = 0.0
        } else if !trackBgView.isHidden, let bgLayer = trackBgView.layer {
            // Smooth GPU fade-out of the outer gray track on 2 -> 1 collapse so no gray tail lingers behind the single pill.
            let fade = CABasicAnimation(keyPath: "opacity")
            fade.preferFullRefreshRate()
            fade.fromValue = Float(trackBgView.alphaValue)
            fade.toValue = 0.0
            fade.duration = 0.075
            fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
            bgLayer.add(fade, forKey: "trackBgCollapseFade")
            trackBgView.alphaValue = 0.0
        }

        guard totalSlots > 0 else {
            let f = NSRect(x: innerInset, y: innerInset, width: max(40, w - innerInset * 2.0), height: h - innerInset * 2.0)
            lastActiveTargetFrame = f
            setFrameNow(activePillSurfaceView, f)
            trimUnusedSeparators()
            return
        }

        let hasVisibleActive = !activeIsHidden
        let inactivePinnedCount = visible.filter { $0.isPinned && !$0.isActive }.count
        let metricsForTrack: (pinnedW: CGFloat, activeW: CGFloat, eachOtherW: CGFloat)
        if let lockedReg = hoverLockedRegularSlotWidth, totalSlots >= 2, phIndex == nil {
            let lockedAct = hoverLockedActiveSlotWidth ?? lockedReg
            metricsForTrack = (36.0, lockedAct, lockedReg)
        } else {
            metricsForTrack = Self.slotMetrics(trackWidth: w, totalSlots: totalSlots, inactivePinnedCount: inactivePinnedCount, hasVisibleActive: hasVisibleActive)
        }
        let pinnedSlotW = metricsForTrack.pinnedW
        let activeW = metricsForTrack.activeW
        let eachOtherW = metricsForTrack.eachOtherW

        // Build unified slot sequence (real visible tabs + optional external drag placeholder gap)
        enum SlotEntry {
            case tab(TabPresentationItem)
            case placeholder
        }
        var slots: [SlotEntry] = visible.map { .tab($0) }
        if let phIndex {
            slots.insert(.placeholder, at: phIndex)
        }

        var inactiveIdx = 0
        var curX: CGFloat = 0
        var animatedFrames: [(NSView, NSRect)] = []
        if canAnimate, let targetTrackFrame {
            animatedFrames.append((trackHostView, targetTrackFrame))
        }
        if canAnimate && abs(trackBgView.frame.width - trackRect.width) > 0.5 {
            animatedFrames.append((trackBgView, trackRect))
        }
        let activeStartOverride = pendingActiveStartFrame
        let activeFadeInSlide = pendingActiveFadeInSlide
        let switchPlan = pendingTabSwitchPlan
        pendingActiveStartFrame = nil
        pendingActiveFadeInSlide = false
        pendingTabSwitchPlan = nil
        var departingInactiveView: NSView?
        var newlyAddedSeparators: [NSView] = []
        defer {
            // Prepare in-place tab-switch content cross-dissolve overlays (zero text dragged across middle tabs!)
            var switchTokenForCompletion: Int?
            if canAnimate, let plan = switchPlan, let targetPillF = animatedFrames.first(where: { $0.0 === activePillSurfaceView })?.1 {
                tabSwitchTransitionToken &+= 1
                let token = tabSwitchTransitionToken
                switchTokenForCompletion = token
                isTabSwitchContentCrossfading = true
                updateActiveHoverControls()

                // Isolate all overlay/alpha setup from any enclosing NSAnimationContext (e.g. back/forward
                // capsule show/hide running with allowsImplicitAnimation = true), which would otherwise
                // turn alphaValue = 0 snaps into 0.24s implicit fades and leak content on frame 0.
                NSAnimationContext.beginGrouping()
                NSAnimationContext.current.duration = 0
                NSAnimationContext.current.allowsImplicitAnimation = false
                CATransaction.begin()
                CATransaction.setDisableActions(true)

                // Hide the gliding pill's real content while the pure glass pill travels underneath anchored slots.
                centeredTitleClipView.layer?.removeAllAnimations()
                pageMenuButton.layer?.removeAllAnimations()
                centeredTitleClipView.alphaValue = 0.0
                pageMenuButton.alphaValue = 0.0

                // Content never moves or resizes during a switch (a resized layer stretches its bitmap, and two
                // labels sliding past each other ghost): outgoing content fades out where it is, then incoming
                // content fades in at its final place as the glass pill arrives.
                let isLongHop = abs(targetPillF.minX - plan.departingStartPillFrame.minX) > 110.0
                let outDuration = min(0.07, duration * 0.3)
                let inDelay = isLongHop ? min(0.11, duration * 0.44) : min(0.08, duration * 0.32)
                let inDuration = max(0.08, min(0.13, duration - inDelay))

                // 1. Promoted tab's old inactive view fades out in place.
                let promotedView = plan.promotedInactiveView
                transientTabSwitchViews.append(promotedView)
                if let pLayer = promotedView.layer {
                    let fadeOut = CABasicAnimation(keyPath: "opacity")
                    fadeOut.preferFullRefreshRate()
                    fadeOut.fromValue = pLayer.presentation()?.opacity ?? pLayer.opacity
                    fadeOut.toValue = 0.0
                    fadeOut.duration = outDuration
                    fadeOut.timingFunction = CAMediaTimingFunction(name: .easeOut)
                    fadeOut.fillMode = .forwards
                    fadeOut.isRemovedOnCompletion = false
                    pLayer.opacity = 0.0
                    pLayer.add(fadeOut, forKey: "tabSwitchPromotedFadeOut")
                }

                // 2. Arriving active tab content overlay (centered favicon + domain) fades in at the target pill.
                //    The right-edge page menu icon stays on the real pageMenuButton inside the gliding pill and
                //    fades in once the pill settles, so it never floats outside the pill's edge mid-glide.
                let pillLightInk = isPrivateMode || theme.prefersLightInk
                let arrivingTextColor: NSColor = isTabOverviewActive || activeIsStartPage
                    ? placeholderSecondaryInk()
                    : (pillLightInk ? NSColor(white: 0.96, alpha: 1.0) : NSColor(white: 0.10, alpha: 1.0))
                let arrivingMenuTint: NSColor = pillLightInk
                    ? NSColor(white: 1.0, alpha: 0.64)
                    : NSColor(white: 0.0, alpha: 0.45)
                let arrivingMenuShown = !pageMenuButton.isHidden && !activeIsStartPage && !isTabOverviewActive
                let arrivingBadgeExtra = CGFloat((distractionBadgeButton.isHidden ? 0 : 1) + (audioButton.isHidden ? 0 : 1)) * 22
                // The pointer still over the pill (the click that switched tabs) brings up the hover close / reload
                // controls as soon as the switch settles: lay the overlay out in those bounds too, so the text
                // and favicon never jump or sit under the close button.
                let pointerInWindow = window?.mouseLocationOutsideOfEventStream ?? NSPoint(x: -1, y: -1)
                let arrivingHovered = !activeIsStartPage && !isTabOverviewActive
                    && targetPillF.contains(trackHostView.convert(pointerInWindow, from: nil))
                let arrivingTitleLeadingInset: CGFloat = arrivingHovered ? 28 : 10
                let arrivingTitleTrailingInset: CGFloat = arrivingHovered
                    ? 60 + arrivingBadgeExtra
                    : (arrivingMenuShown ? 34 + arrivingBadgeExtra : 12)
                let arrivingOverlay = TabSwitchActiveContentOverlay(
                    frame: targetPillF,
                    domainText: activeDisplayLabel.stringValue,
                    lineBreakMode: activeDisplayLabel.lineBreakMode,
                    textColor: arrivingTextColor,
                    iconImage: centeredFaviconView.image,
                    iconTint: centeredFaviconView.contentTintColor,
                    showsPageMenu: false,
                    pageMenuIcon: Self.makePageMenuIcon(),
                    pageMenuTint: arrivingMenuTint,
                    // The real page menu button fades in over the pill's trailing slot, so lay the text out
                    // in the same width the settled label gets (`centeredTitleTrailingConstraint`); otherwise
                    // the domain runs under the menu icon mid-switch and then snaps to a truncated label.
                    leadingInset: arrivingTitleLeadingInset,
                    trailingInset: arrivingTitleTrailingInset
                )
                arrivingOverlay.layer?.zPosition = 12
                trackHostView.addSubview(arrivingOverlay)
                transientTabSwitchViews.append(arrivingOverlay)
                // Rasterize overlay contents synchronously before the CA transaction commits so frame 0 is never blank.
                arrivingOverlay.displayIfNeeded()
                arrivingOverlay.animateFadeIn(delay: inDelay, duration: inDuration)

                if !pageMenuButton.isHidden && !activeIsStartPage && !isTabOverviewActive, let pmLayer = pageMenuButton.layer {
                    let menuDelay = max(inDelay, duration * 0.72)
                    let menuDuration = max(0.06, duration - menuDelay)
                    pageMenuButton.alphaValue = 1.0
                    pmLayer.add(
                        TabSwitchActiveContentOverlay.delayedFadeIn(delay: menuDelay, duration: menuDuration),
                        forKey: "tabSwitchPageMenuFadeIn"
                    )
                }

                // 3. Departing active tab domain/menu overlay fades out where it was; its new inactive view
                //    (already at its final slot) fades in after it.
                if let depView = departingInactiveView, let dLayer = depView.layer {
                    depView.alphaValue = 1.0
                    dLayer.add(
                        TabSwitchActiveContentOverlay.delayedFadeIn(delay: inDelay, duration: inDuration),
                        forKey: "tabSwitchDepartingFadeIn"
                    )
                }
                if let depSnap = plan.departingSnapshot {
                    let depOverlay = TabSwitchActiveContentOverlay(
                        frame: plan.departingStartPillFrame,
                        domainText: depSnap.domainText,
                        lineBreakMode: depSnap.lineBreakMode,
                        textColor: depSnap.textColor,
                        iconImage: depSnap.iconImage,
                        iconTint: depSnap.iconTint,
                        showsPageMenu: depSnap.showsPageMenu,
                        pageMenuIcon: Self.makePageMenuIcon(),
                        pageMenuTint: depSnap.pageMenuTint
                    )
                    depOverlay.layer?.zPosition = 12
                    trackHostView.addSubview(depOverlay)
                    transientTabSwitchViews.append(depOverlay)
                    depOverlay.displayIfNeeded()
                    depOverlay.animateFadeOut(duration: outDuration)
                }

                // 4. Whisper-subtle optical translucency softening on multi-tab hops so crossing middle tabs looks like light glass.
                if isLongHop, let glassLayer = activePillGlassHost.layer {
                    let soft = CAKeyframeAnimation(keyPath: "opacity")
                    soft.preferFullRefreshRate()
                    soft.values = [1.0, 0.90, 1.0]
                    soft.keyTimes = [0.0, 0.45, 1.0]
                    soft.duration = duration
                    soft.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                    glassLayer.add(soft, forKey: "activePillGlideSoftness")
                }

                CATransaction.commit()
                NSAnimationContext.endGrouping()
            } else if let depView = departingInactiveView {
                depView.alphaValue = 1.0
            }

            if !animatedFrames.isEmpty {
                beginFocusRingDeferral()
                // If opening a brand-new active tab, position and lay it out at its crisp full target width
                // inside a zero-duration group first so Auto Layout never renders a cramped stub during GPU slide-in.
                let newActiveTargetFrame = activeFadeInSlide
                    ? animatedFrames.first(where: { $0.0 === activePillSurfaceView })?.1
                    : nil
                if let targetF = newActiveTargetFrame {
                    NSAnimationContext.beginGrouping()
                    NSAnimationContext.current.duration = 0
                    NSAnimationContext.current.allowsImplicitAnimation = false
                    CATransaction.begin()
                    CATransaction.setDisableActions(true)
                    activePillSurfaceView.layer?.removeAllAnimations()
                    activePillGlassHost.layer?.removeAllAnimations()
                    activePillGlassView?.layer?.removeAllAnimations()
                    activePillSDROutlineView.layer?.removeAllAnimations()
                    activePillSurfaceView.frame = targetF
                    activePillSurfaceView.alphaValue = 1.0
                    activePillSurfaceView.layoutSubtreeIfNeeded()
                    CATransaction.commit()
                    NSAnimationContext.endGrouping()
                }
                NSAnimationContext.runAnimationGroup({ ctx in
                    ctx.duration = duration
                    ctx.timingFunction = timingFunction
                    ctx.allowsImplicitAnimation = true
                    for (v, f) in animatedFrames {
                        if v === activePillSurfaceView && newActiveTargetFrame != nil {
                            continue
                        }
                        v.animator().frame = f
                        let isFadeOutTransient = (v === switchPlan?.promotedInactiveView) || (v is TabSwitchActiveContentOverlay)
                        if v !== trackBgView && !isFadeOutTransient && !newlyAddedSeparators.contains(where: { $0 === v }) {
                            v.animator().alphaValue = 1.0
                        }
                        if v is TabSwitchActiveContentOverlay {
                            v.layoutSubtreeIfNeeded()
                        }
                    }
                    // Drive Auto Layout inside the implicit GPU animation context so NSGlassEffectView's
                    // internal glass sublayers and trailing buttons animate in locked 120fps GPU sync.
                    trackBgView.layoutSubtreeIfNeeded()
                    if newActiveTargetFrame == nil {
                        activePillSurfaceView.layoutSubtreeIfNeeded()
                    }
                    // Override activePillSurfaceView's GPU fromValue so a promoted/switched tab glides cleanly
                    // from its exact live on-screen presentation geometry with zero flush().
                    if let startF = activeStartOverride,
                       let targetF = animatedFrames.first(where: { $0.0 === activePillSurfaceView })?.1,
                       let layer = activePillSurfaceView.layer {
                        let ap = layer.anchorPoint
                        let fromPos = CGPoint(x: startF.minX + startF.width * ap.x, y: startF.minY + startF.height * ap.y)
                        let toPos = CGPoint(x: targetF.minX + targetF.width * ap.x, y: targetF.minY + targetF.height * ap.y)
                        let pa = CABasicAnimation(keyPath: "position")
                        pa.preferFullRefreshRate()
                        pa.fromValue = NSValue(point: fromPos)
                        pa.toValue = NSValue(point: toPos)
                        pa.duration = duration
                        pa.timingFunction = timingFunction
                        layer.add(pa, forKey: "position")

                        let ba = CABasicAnimation(keyPath: "bounds")
                        ba.preferFullRefreshRate()
                        ba.fromValue = NSValue(rect: NSRect(origin: .zero, size: startF.size))
                        ba.toValue = NSValue(rect: NSRect(origin: .zero, size: targetF.size))
                        ba.duration = duration
                        ba.timingFunction = timingFunction
                        layer.add(ba, forKey: "bounds")
                    } else if let targetF = newActiveTargetFrame, let layer = activePillSurfaceView.layer {
                        let ap = layer.anchorPoint
                        let toPos = CGPoint(x: targetF.minX + targetF.width * ap.x, y: targetF.minY + targetF.height * ap.y)
                        let fromPos = CGPoint(x: toPos.x - 16.0, y: toPos.y)
                        let pa = CABasicAnimation(keyPath: "position")
                        pa.preferFullRefreshRate()
                        pa.fromValue = NSValue(point: fromPos)
                        pa.toValue = NSValue(point: toPos)
                        pa.duration = duration
                        pa.timingFunction = timingFunction
                        layer.add(pa, forKey: "position")

                        let op = CABasicAnimation(keyPath: "opacity")
                        op.preferFullRefreshRate()
                        op.fromValue = 0.0
                        op.toValue = 1.0
                        op.duration = min(0.15, duration)
                        op.timingFunction = CAMediaTimingFunction(name: .easeOut)
                        layer.add(op, forKey: "opacity")
                    }
                    // Newly appearing dividers fade in smoothly after departing pill clears their seam.
                    let nowMedia = CACurrentMediaTime()
                    for sep in newlyAddedSeparators {
                        if let sLayer = sep.layer {
                            let fadeIn = CABasicAnimation(keyPath: "opacity")
                            fadeIn.preferFullRefreshRate()
                            fadeIn.fromValue = 0.0
                            fadeIn.toValue = 1.0
                            fadeIn.beginTime = nowMedia + 0.05
                            fadeIn.duration = min(0.18, duration)
                            fadeIn.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                            fadeIn.fillMode = .backwards
                            sLayer.opacity = 1.0
                            sLayer.add(fadeIn, forKey: "sepFadeIn")
                        } else {
                            sep.animator().alphaValue = 1.0
                        }
                    }
                }, completionHandler: { [weak self] in
                    guard let self else { return }
                    if self.singleAddressOnlyMode {
                        self.trackBgView.isHidden = true
                        self.trackBgView.alphaValue = 0.0
                    }
                    if let token = switchTokenForCompletion, self.tabSwitchTransitionToken == token {
                        self.cancelTabSwitchOverlays(restoreActiveContent: true)
                    }
                    self.endFocusRingDeferral()
                })
            } else {
                if let token = switchTokenForCompletion, tabSwitchTransitionToken == token {
                    cancelTabSwitchOverlays(restoreActiveContent: true)
                }
                flushDeferredFocusRingIfReady()
            }
        }

        // Distribute any `floor(...)` remainder from `slotMetrics` (+1pt across regular inactive slots,
        // with any remaining fraction absorbed by the last slot) so the rightmost tab always lands flush
        // at `trackWidth` (`innerInset` from the track's right edge) with zero extra trailing overhang.
        var trailingRemainderPx: Int = 0
        let distributeRemainder = (hoverLockedRegularSlotWidth == nil && slots.count >= 2)
        if distributeRemainder {
            let regularSlots = max(0, totalSlots - inactivePinnedCount)
            let regularInactiveCount = max(0, regularSlots - (hasVisibleActive ? 1 : 0))
            let pinnedGap: CGFloat = (inactivePinnedCount > 0 && regularSlots > 0) ? SafariMetrics.pinnedGroupGap : 0.0
            let interGaps: CGFloat = CGFloat(max(0, regularSlots - 1)) * SafariMetrics.tabPillSpacing
            let usedW = CGFloat(inactivePinnedCount) * pinnedSlotW
                + pinnedGap
                + interGaps
                + (hasVisibleActive ? activeW : 0.0)
                + CGFloat(regularInactiveCount) * eachOtherW
            let rem = Int(floor(max(0.0, w - usedW) + 0.001))
            if rem > 0 {
                trailingRemainderPx = rem
            }
        }

        for (slotIdx, entry) in slots.enumerated() {
            let isLastSlot = (slotIdx == slots.count - 1)
            let slotW: CGFloat
            let isAct: Bool
            let isPlaceholder: Bool
            let isInactivePinned: Bool

            switch entry {
            case .placeholder:
                isAct = false
                isPlaceholder = true
                isInactivePinned = false
                var phW = eachOtherW
                if trailingRemainderPx > 0 {
                    phW += 1.0
                    trailingRemainderPx -= 1
                }
                if isLastSlot && distributeRemainder {
                    phW = max(phW, w - curX)
                }
                slotW = phW
                lastExternalPlaceholderSlotRectInTrack = NSRect(
                    x: curX + innerInset,
                    y: innerInset,
                    width: max(40.0, slotW - innerInset * 2.0),
                    height: h - innerInset * 2.0
                )

            case .tab(let tab):
                isPlaceholder = false
                isAct = tab.isActive
                isInactivePinned = tab.isPinned && !tab.isActive
                if isAct {
                    var actW = activeW
                    if isLastSlot && distributeRemainder {
                        actW = max(actW, w - curX)
                    }
                    slotW = actW
                    let f = NSRect(x: curX + innerInset, y: innerInset, width: max(40, slotW - innerInset * 2.0), height: h - innerInset * 2.0)
                    lastActiveTargetFrame = f
                    let cr = f.height * 0.5
                    activePillSurfaceView.layer?.cornerRadius = cr
                    activePillSDROutlineView.layer?.cornerRadius = cr
                    activePillHoverTintView.layer?.cornerRadius = cr
                    activePillGlassView?.cornerRadius = cr
                    progressBarHostView.layer?.cornerRadius = cr
                    hdrHighlightView.cornerRadius = cr
                    if (activePillSurfaceView.layer?.shadowOpacity ?? 0) > 0.001, f.width > 1, f.height > 1 {
                        let newPath = CGPath(roundedRect: NSRect(origin: .zero, size: f.size), cornerWidth: cr, cornerHeight: cr, transform: nil)
                        if canAnimate, let layer = activePillSurfaceView.layer, let oldPath = layer.presentation()?.shadowPath ?? layer.shadowPath {
                            let sp = CABasicAnimation(keyPath: "shadowPath")
                            sp.preferFullRefreshRate()
                            sp.fromValue = oldPath
                            sp.toValue = newPath
                            sp.duration = duration
                            sp.timingFunction = timingFunction
                            layer.add(sp, forKey: "shadowPath")
                        }
                        activePillSurfaceView.layer?.shadowPath = newPath
                    }
                    if compactDraggingTabId != tab.id {
                        if canAnimate {
                            animatedFrames.append((activePillSurfaceView, f))
                        } else {
                            setFrameNow(activePillSurfaceView, f)
                        }
                    }
                    if canAnimate {
                        if isEditingAddress {
                            pendingAnimatedFocusRing = true
                        }
                        let geom = focusRingGeometry(forPillFrame: f)
                        focusRingOverlay.setFocusRing(frame: geom.rect, lineWidth: geom.lineWidth, visible: false, animated: false)
                    } else {
                        updateActiveFocusRing(forFrame: f, editing: isEditingAddress, animated: false)
                    }
                } else {
                    var inactW = tab.isPinned ? pinnedSlotW : eachOtherW
                    if !tab.isPinned && trailingRemainderPx > 0 {
                        inactW += 1.0
                        trailingRemainderPx -= 1
                    }
                    if isLastSlot && distributeRemainder && !tab.isPinned {
                        inactW = max(inactW, w - curX)
                    }
                    slotW = inactW
                    if inactiveIdx < inactiveTabViews.count {
                        let v = inactiveTabViews[inactiveIdx]
                        let f = NSRect(x: curX, y: 0, width: max(20, slotW), height: h)
                        if canAnimate && switchPlan != nil && tab.id == switchPlan?.departingTabID {
                            // Demoted tab: placed at its final slot now, faded in by the switch plan (never stretched).
                            setFrameNow(v, f)
                            departingInactiveView = v
                        } else if compactDraggingTabId != tab.id {
                            if canAnimate {
                                if v.frame.width < 1 { v.frame = NSRect(x: f.minX, y: 0, width: 0, height: h) }
                                animatedFrames.append((v, f))
                            } else {
                                setFrameNow(v, f)
                                v.alphaValue = 1.0
                            }
                        }
                    }
                    inactiveIdx += 1
                }
            }

            // Determine exact inter-tab spacing: 4pt between pinned group and normal group, 1pt between normal tabs.
            let nextIsRegular: Bool = {
                guard slotIdx + 1 < slots.count else { return false }
                if case .tab(let nt) = slots[slotIdx + 1] { return !(nt.isPinned && !nt.isActive) }
                return true
            }()
            let stepGap: CGFloat = {
                guard slotIdx + 1 < slots.count else { return 0.0 }
                if isInactivePinned && nextIsRegular { return SafariMetrics.pinnedGroupGap }
                if !isInactivePinned && nextIsRegular { return SafariMetrics.tabPillSpacing }
                return 0.0
            }()

            // 1pt × 16pt vertical hairline between adjacent inactive regular tabs, stably keyed by tab-pair
            // so surviving dividers glide smoothly and touching dividers anticipate & dissolve cleanly.
            if !isAct && !isPlaceholder && !isInactivePinned && slotIdx < slots.count - 1 {
                if case .tab(let leftTab) = entry,
                   case .tab(let nextTab) = slots[slotIdx + 1],
                   !nextTab.isActive && !nextTab.isPinned {
                    let pairKey = "\(leftTab.id)|\(nextTab.id)"
                    let sepFrame = NSRect(x: round(curX + slotW + stepGap * 0.5) - 0.5, y: 10, width: 1, height: 16)
                    let sep: NSView
                    if let existing = separatorViewsByKey[pairKey] {
                        sep = existing
                        if canAnimate && abs(sep.frame.minX - sepFrame.minX) > 0.5 {
                            animatedFrames.append((sep, sepFrame))
                        } else {
                            setFrameNow(sep, sepFrame)
                        }
                        sep.alphaValue = 1.0
                    } else {
                        sep = NSView(frame: sepFrame)
                        sep.wantsLayer = true
                        sep.layer?.zPosition = 8
                        trackHostView.addSubview(sep, positioned: .below, relativeTo: activePillSurfaceView)
                        separatorViewsByKey[pairKey] = sep
                        if canAnimate {
                            sep.alphaValue = 0.0
                            newlyAddedSeparators.append(sep)
                        }
                    }
                    sep.layer?.backgroundColor = theme.tabDividerColor.cgColor
                    sep.isHidden = false
                    usedSeparatorKeys.insert(pairKey)
                }
            }
            curX += slotW + stepGap
        }
        trimUnusedSeparators(keeping: usedSeparatorKeys, animated: canAnimate)
    }

    private func trimUnusedSeparators(keeping usedKeys: Set<String> = [], animated: Bool = false) {
        let staleKeys = separatorViewsByKey.keys.filter { !usedKeys.contains($0) }
        for key in staleKeys {
            guard let sep = separatorViewsByKey.removeValue(forKey: key) else { continue }
            if animated, let sLayer = sep.layer {
                transientSeparatorViews.append(sep)
                let fadeOut = CABasicAnimation(keyPath: "opacity")
                fadeOut.preferFullRefreshRate()
                fadeOut.fromValue = sLayer.presentation()?.opacity ?? sLayer.opacity
                fadeOut.toValue = 0.0
                fadeOut.duration = 0.08
                fadeOut.timingFunction = CAMediaTimingFunction(name: .easeOut)
                fadeOut.fillMode = .forwards
                fadeOut.isRemovedOnCompletion = false
                sLayer.opacity = 0.0
                sLayer.add(fadeOut, forKey: "sepFadeOut")
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.09) { [weak self, weak sep] in
                    guard let sep else { return }
                    sep.removeFromSuperview()
                    self?.transientSeparatorViews.removeAll { $0 === sep }
                }
            } else {
                sep.removeFromSuperview()
            }
        }
    }

    // MARK: - Progress & Adaptive Appearance

    private func stopProgressTrickleTimer() {
        progressTrickleTimer?.invalidate()
        progressTrickleTimer = nil
    }

    private func startPreResponseTrickleTimer() {
        stopProgressTrickleTimer()
        let timer = Timer.scheduledTimer(withTimeInterval: 0.16, repeats: true) { [weak self] _ in
            guard let self, self.wasProgressLoading else {
                self?.stopProgressTrickleTimer()
                return
            }
            // Gently trickle up to 0.28 while waiting for initial server response (TTFB),
            // then yield completely to Chromium's real OnLoadingProgressChange milestones.
            if self.displayedProgress >= 0.28 {
                self.stopProgressTrickleTimer()
                return
            }
            let remaining = 0.28 - self.displayedProgress
            self.displayedProgress = min(0.28, self.displayedProgress + max(0.008, remaining * 0.16))
            self.updateProgressBarFrame(animated: true, duration: 0.16)
        }
        RunLoop.main.add(timer, forMode: .common)
        progressTrickleTimer = timer
    }

    private func updateProgress(_ progress: Double, isLoading: Bool, urlString: String, tabID: String) {
        let switchedTab = (tabID != progressTabID)
        let clampedRaw = max(0.0, min(1.0, progress))
        progressTabID = tabID

        if switchedTab {
            progressFadeWorkItem?.cancel()
            progressFadeWorkItem = nil
            progressShowWorkItem?.cancel()
            progressShowWorkItem = nil
            isShowingLoadingUI = false
            stopProgressTrickleTimer()
            progressBarLayer.removeAllAnimations()
            wasProgressLoading = false
            displayedProgress = 0.0
            lastRawProgress = 0.0
            progressURLString = urlString

            if !isLoading {
                progressBarHostView.isHidden = true
                progressBarHostView.alphaValue = 0.0
                updateProgressBarFrame(animated: false)
                updateActiveHoverControls()
                return
            }

            // Returning to a tab that is already visibly mid-load: resume its live progress immediately
            // without resetting the bar to 0% or delaying 140ms as if loading restarted from scratch.
            if clampedRaw > 0.05 && clampedRaw < 0.99 {
                if pendingImmediateLoadingTabID == tabID {
                    pendingImmediateLoadingTabID = nil
                }
                let resumedProgress = max(0.08, min(0.95, clampedRaw))
                wasProgressLoading = true
                lastRawProgress = clampedRaw
                displayedProgress = resumedProgress
                progressBarLayer.backgroundColor = HDRColorFactory.accentColor(for: window?.screen, alpha: 0.92).cgColor
                isShowingLoadingUI = true
                progressBarHostView.isHidden = false
                progressBarHostView.alphaValue = 1.0
                updateProgressBarFrame(animated: false)
                updateActiveHoverControls()
                if displayedProgress < 0.28 {
                    startPreResponseTrickleTimer()
                } else {
                    stopProgressTrickleTimer()
                }
                return
            }
        }

        let immediate = isLoading && (pendingImmediateLoadingTabID == tabID)
        if pendingImmediateLoadingTabID == tabID {
            pendingImmediateLoadingTabID = nil
        }

        let restartedNavigation = isLoading && (
            immediate ||
            !wasProgressLoading ||
            (clampedRaw <= 0.05 && lastRawProgress >= 0.20) ||
            (!urlString.isEmpty && urlString != progressURLString && clampedRaw <= 0.15 && displayedProgress > 0.35)
        )
        lastRawProgress = clampedRaw
        if !urlString.isEmpty {
            progressURLString = urlString
        }

        if isLoading {
            progressFadeWorkItem?.cancel()
            progressFadeWorkItem = nil
            progressBarLayer.backgroundColor = HDRColorFactory.accentColor(for: window?.screen, alpha: 0.92).cgColor

            if restartedNavigation {
                wasProgressLoading = true
                progressShowWorkItem?.cancel()
                progressShowWorkItem = nil
                progressBarLayer.removeAllAnimations()

                // If Chromium hasn't reset progress from a prior page yet (`>= 0.99`), start cleanly at 0.08
                let effectiveRaw = (clampedRaw >= 0.99) ? 0.0 : clampedRaw
                let initialTarget = max(0.08, min(0.92, effectiveRaw))
                displayedProgress = initialTarget

                let w = activePillSurfaceView.bounds.width > 1.0 ? activePillSurfaceView.bounds.width : lastActiveTargetFrame.width
                lastProgressBarWidth = w
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                progressBarLayer.frame = CGRect(x: 0, y: 0, width: 0.0, height: 2.5)
                CATransaction.commit()

                if immediate {
                    // Explicit user reload: show the progress bar and Stop control immediately (0 ms grace delay).
                    isShowingLoadingUI = true
                    updateActiveHoverControls()
                    progressBarHostView.isHidden = false
                    progressBarHostView.alphaValue = 1.0
                    updateProgressBarFrame(animated: true, duration: 0.14)
                    if displayedProgress < 0.28 {
                        startPreResponseTrickleTimer()
                    } else {
                        stopProgressTrickleTimer()
                    }
                } else {
                    isShowingLoadingUI = false
                    updateActiveHoverControls()
                    progressBarHostView.isHidden = true
                    progressBarHostView.alphaValue = 0.0

                    // Safari-style 140ms grace delay: fast/cached/BFCache navigations finish silently without flashing
                    // a progress bar or swapping the Page Menu icon to an X.
                    let showWork = DispatchWorkItem { [weak self] in
                        guard let self, self.wasProgressLoading else { return }
                        self.isShowingLoadingUI = true
                        self.updateActiveHoverControls()
                        self.progressBarHostView.isHidden = false
                        NSAnimationContext.runAnimationGroup { ctx in
                            ctx.duration = 0.14
                            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                            self.progressBarHostView.animator().alphaValue = 1.0
                        }
                        self.updateProgressBarFrame(animated: true, duration: 0.18)
                        if self.displayedProgress < 0.28 {
                            self.startPreResponseTrickleTimer()
                        } else {
                            self.stopProgressTrickleTimer()
                        }
                    }
                    progressShowWorkItem = showWork
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.14, execute: showWork)
                }
            } else {
                // Real Chromium progress update during active navigation: track monotonically up to 0.98
                let nextTarget = min(0.98, clampedRaw)
                if nextTarget > displayedProgress + 0.005 {
                    displayedProgress = nextTarget
                    if displayedProgress >= 0.28 {
                        stopProgressTrickleTimer()
                    }
                    if isShowingLoadingUI {
                        progressBarHostView.isHidden = false
                        progressBarHostView.alphaValue = 1.0
                        updateProgressBarFrame(animated: true, duration: 0.20)
                    }
                }
            }
        } else if wasProgressLoading {
            wasProgressLoading = false
            let wasVisible = isShowingLoadingUI
            progressShowWorkItem?.cancel()
            progressShowWorkItem = nil
            isShowingLoadingUI = false
            updateActiveHoverControls()
            stopProgressTrickleTimer()
            guard wasVisible else {
                progressBarHostView.isHidden = true
                progressBarHostView.alphaValue = 0.0
                return
            }
            displayedProgress = 1.0
            progressBarLayer.backgroundColor = HDRColorFactory.accentColor(for: window?.screen, alpha: 0.92).cgColor
            updateProgressBarFrame(animated: true, duration: 0.18)

            progressFadeWorkItem?.cancel()
            let fadeWork = DispatchWorkItem { [weak self] in
                guard let self, !self.wasProgressLoading else { return }
                NSAnimationContext.runAnimationGroup({ ctx in
                    ctx.duration = 0.24
                    ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                    self.progressBarHostView.animator().alphaValue = 0.0
                }, completionHandler: { [weak self] in
                    guard let self, !self.wasProgressLoading else { return }
                    self.progressBarHostView.isHidden = true
                    self.displayedProgress = 0.0
                    self.lastRawProgress = 0.0
                })
            }
            progressFadeWorkItem = fadeWork
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.16, execute: fadeWork)
        }
    }

    private func syncProgressBarWidthIfNeeded() {
        let w = activePillSurfaceView.bounds.width > 1.0 ? activePillSurfaceView.bounds.width : lastActiveTargetFrame.width
        guard w > 1.0, abs(w - lastProgressBarWidth) > 0.5 else { return }
        lastProgressBarWidth = w
        guard !progressBarHostView.isHidden else { return }
        updateProgressBarFrame(animated: false)
    }

    private func updateProgressBarFrame(animated: Bool = false, duration: CFTimeInterval = 0.18) {
        let w = activePillSurfaceView.bounds.width > 1.0 ? activePillSurfaceView.bounds.width : lastActiveTargetFrame.width
        guard w > 1.0 else { return }
        lastProgressBarWidth = w
        let barHeight: CGFloat = 2.5
        // PassthroughTrackView is non-flipped (y = 0 is bottom edge); clipped cleanly by progressBarHostView's pill radius
        let targetFrame = CGRect(x: 0, y: 0, width: w * CGFloat(max(0.0, min(1.0, displayedProgress))), height: barHeight)
        CATransaction.begin()
        CATransaction.setDisableActions(!animated)
        if animated {
            CATransaction.setAnimationDuration(duration)
            CATransaction.setAnimationTimingFunction(CAMediaTimingFunction(controlPoints: 0.22, 1.0, 0.36, 1.0))
        }
        progressBarLayer.frame = targetFrame
        CATransaction.commit()
    }

    private var activePillPrefersLightInk: Bool {
        isPrivateMode || theme.prefersLightInk
    }

    private func placeholderSecondaryInk() -> NSColor {
        if isPrivateMode {
            return NSColor.white.withAlphaComponent(0.76)
        }
        return theme.prefersLightInk
            ? NSColor.white.withAlphaComponent(0.68)
            : NSColor(srgbRed: 0.478, green: 0.478, blue: 0.490, alpha: 1.0) // Real Safari #7A7A7D
    }

    private func applyAppearanceToSubviews(animated: Bool = false) {
        // Track background smooth 0.22s color crossfade (exact SafariumTabBarView.swift:798)
        let useGlassTrack = BrowserSettings.shared.refractiveGlassToolbar
        let hdrDisabled = BrowserSettings.shared.isToolbarGlassHDRDisabled
        if #available(macOS 26.0, *), let tgv = trackGlassView {
            tgv.isHidden = !useGlassTrack
            if useGlassTrack {
                let trackTint: NSColor = {
                    if hdrDisabled {
                        return theme.prefersLightInk
                            ? NSColor(srgbRed: 0.24, green: 0.24, blue: 0.27, alpha: 0.36)
                            : NSColor.black.withAlphaComponent(0.085)
                    }
                    return theme.prefersLightInk
                        ? NSColor.black.withAlphaComponent(0.22)
                        : NSColor.black.withAlphaComponent(0.055)
                }()
                tgv.apply(
                    prefersLightInk: theme.prefersLightInk,
                    tintColor: trackTint,
                    hdrDisabled: hdrDisabled,
                    animated: animated
                )
            }
        }
        let targetTrackCg: CGColor = {
            if useGlassTrack {
                if hdrDisabled {
                    return (theme.prefersLightInk
                        ? NSColor.white.withAlphaComponent(0.06)
                        : NSColor.black.withAlphaComponent(0.035)).cgColor
                }
                return (theme.prefersLightInk
                    ? NSColor.clear
                    : NSColor.black.withAlphaComponent(0.045)).cgColor
            }
            if !theme.prefersLightInk {
                // Exact real macOS 27.3 Safari compact tab track (#E8E8E8 focused / #E7E7E7 unfocused over #FFFFFF toolbar).
                return NSColor.black.withAlphaComponent(isWindowFocused ? 0.09 : 0.095).cgColor
            }
            return theme.tabTrackBackgroundColor.cgColor
        }()
        if lastTrackBgColor != targetTrackCg {
            if animated, let prev = lastTrackBgColor, let layer = trackBgView.layer {
                let anim = CABasicAnimation(keyPath: "backgroundColor")
                anim.preferFullRefreshRate()
                anim.fromValue = prev
                anim.toValue = targetTrackCg
                anim.duration = 0.22
                anim.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                layer.add(anim, forKey: "trackBgFade")
            }
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            trackBgView.layer?.backgroundColor = targetTrackCg
            CATransaction.commit()
            lastTrackBgColor = targetTrackCg
        }
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        if useGlassTrack && hdrDisabled {
            trackBgView.layer?.borderWidth = 0.5
            trackBgView.layer?.borderColor = (theme.prefersLightInk
                ? NSColor.white.withAlphaComponent(0.16)
                : NSColor.black.withAlphaComponent(0.12)).cgColor
        } else {
            trackBgView.layer?.borderWidth = 0.0
            trackBgView.layer?.borderColor = nil
        }
        CATransaction.commit()

        // Native Liquid Glass active pill (or exact macOS 27 Safari Private dark charcoal `#5B5B5E` active pill!)
        let screen = window?.screen ?? NSScreen.main
        let exposure = SafariMetrics.activeTabLinearExposure(for: screen)
        let fill = theme.activeTabFillColor.usingColorSpace(.sRGB) ?? theme.activeTabFillColor
        let pillLightInk = activePillPrefersLightInk

        CATransaction.begin()
        if animated {
            CATransaction.setAnimationDuration(SafariMetrics.topEdgeTintAnimationDuration)
            CATransaction.setAnimationTimingFunction(CAMediaTimingFunction(controlPoints: 0.25, 0.1, 0.25, 1.0))
        } else {
            CATransaction.setDisableActions(true)
        }
        activePillGlassView?.alphaValue = isEditingAddress || isPrivateMode ? 1 : theme.toolbarMaterialOpacity
        var showSinglePillSDROutline = false
        var showSinglePillLightHairline = false
        if isEditingAddress {
            // Focused state: native macOS 27 Tahoe translucent Liquid Glass (SDR, zero opaque black/white block)
            if #available(macOS 26.0, *) {
                activePillSurfaceView.layer?.preferredDynamicRange = .standard
            }
            if isPrivateMode {
                activePillGlassHost.isHidden = true
                activePillSurfaceView.layer?.backgroundColor = NSColor(srgbRed: 0.28, green: 0.28, blue: 0.30, alpha: 1.0).cgColor
                activePillSurfaceView.layer?.borderWidth = 0.0
            } else if #available(macOS 26.0, *), let gv = activePillGlassView {
                activePillGlassHost.isHidden = false
                activePillGlassHost.layer?.preferredDynamicRange = .standard
                gv.setDynamicRange(.standard)
                gv.effectIsInteractive = false
                gv.cornerRadius = activePillSurfaceView.layer?.cornerRadius ?? SafariMetrics.tabInnerCornerRadius
                if theme.prefersLightInk {
                    gv.apply(
                        prefersLightInk: true,
                        tintColor: NSColor.black.withAlphaComponent(0.18),
                        hdrDisabled: hdrDisabled,
                        animated: animated
                    )
                    activePillSurfaceView.layer?.backgroundColor = NSColor.clear.cgColor
                } else {
                    // Pure SDR translucent white fill — hide NSGlassEffectView so zero HDR/EDR glow appears
                    activePillGlassHost.isHidden = true
                    activePillSurfaceView.layer?.backgroundColor = NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.84).cgColor
                }
                activePillSurfaceView.layer?.borderWidth = 0.0
            } else {
                activePillGlassHost.isHidden = true
                activePillSurfaceView.layer?.backgroundColor = theme.prefersLightInk
                    ? NSColor(srgbRed: 0.18, green: 0.18, blue: 0.20, alpha: 0.55).cgColor
                    : NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 0.85).cgColor
                activePillSurfaceView.layer?.borderWidth = 0.5
                activePillSurfaceView.layer?.borderColor = NSColor.black.withAlphaComponent(0.18).cgColor
            }
        } else if isPrivateMode {
            if #available(macOS 26.0, *) {
                activePillSurfaceView.layer?.preferredDynamicRange = .standard
            }
            activePillGlassHost.isHidden = false
            let privColor = theme.prefersLightInk
                ? NSColor(srgbRed: 0.32, green: 0.32, blue: 0.345, alpha: 0.94)
                : NSColor(srgbRed: 0.355, green: 0.355, blue: 0.370, alpha: 0.94)
            if #available(macOS 26.0, *), let gv = activePillGlassView {
                gv.cornerRadius = activePillSurfaceView.layer?.cornerRadius ?? SafariMetrics.tabInnerCornerRadius
                gv.apply(prefersLightInk: true, tintColor: privColor, hdrDisabled: hdrDisabled, animated: animated)
            }
            activePillSurfaceView.layer?.backgroundColor = privColor.cgColor
            if theme.prefersLightInk {
                activePillSurfaceView.layer?.borderWidth = 0.5
                activePillSurfaceView.layer?.borderColor = NSColor.white.withAlphaComponent(0.22).cgColor
                activePillSurfaceView.layer?.shadowColor = NSColor.black.cgColor
                activePillSurfaceView.layer?.shadowOpacity = 0.28
                activePillSurfaceView.layer?.shadowRadius = 3.0
                activePillSurfaceView.layer?.shadowOffset = CGSize(width: 0, height: -1)
                if activePillSurfaceView.bounds.width > 1, activePillSurfaceView.bounds.height > 1 {
                    let radius = activePillSurfaceView.bounds.height * 0.5
                    activePillSurfaceView.layer?.shadowPath = CGPath(roundedRect: activePillSurfaceView.bounds, cornerWidth: radius, cornerHeight: radius, transform: nil)
                }
            } else {
                activePillSurfaceView.layer?.borderWidth = 0.0
                activePillSurfaceView.layer?.borderColor = nil
                activePillSurfaceView.layer?.shadowOpacity = 0.0
                activePillSurfaceView.layer?.shadowPath = nil
            }
        } else if #available(macOS 26.0, *), let gv = activePillGlassView {
            let isStandalone = singleAddressOnlyMode
            let pillRange: CALayer.DynamicRange = (theme.prefersLightInk || hdrDisabled || isStandalone) ? .standard : .constrainedHigh
            if activePillSurfaceView.layer?.preferredDynamicRange != pillRange {
                activePillSurfaceView.layer?.preferredDynamicRange = pillRange
            }
            if activePillGlassHost.layer?.preferredDynamicRange != pillRange {
                activePillGlassHost.layer?.preferredDynamicRange = pillRange
            }
            gv.setDynamicRange(pillRange)
            activePillGlassHost.isHidden = false
            gv.effectIsInteractive = isStandalone
            gv.cornerRadius = activePillSurfaceView.layer?.cornerRadius ?? SafariMetrics.tabInnerCornerRadius
            var pillGlassTint: NSColor? = nil
            if theme.prefersLightInk && BrowserSettings.shared.isSoftEdgeToolbarActive {
                pillGlassTint = isStandalone ? theme.glassTintColor : NSColor.black.withAlphaComponent(0.12)
                activePillSurfaceView.layer?.backgroundColor = NSColor.clear.cgColor
                activePillSurfaceView.layer?.borderWidth = 0
                activePillSurfaceView.layer?.shadowOpacity = 0
                activePillSurfaceView.layer?.shadowPath = nil
                showSinglePillSDROutline = hdrDisabled
            } else if !isWindowFocused {
                if isStandalone {
                    activePillGlassHost.isHidden = false
                    if hdrDisabled {
                        pillGlassTint = theme.glassTintColor ?? (theme.prefersLightInk
                            ? NSColor(srgbRed: 0.28, green: 0.28, blue: 0.31, alpha: 0.42)
                            : NSColor.black.withAlphaComponent(0.065))
                    } else {
                        pillGlassTint = theme.glassTintColor
                    }
                    activePillSurfaceView.layer?.backgroundColor = NSColor.clear.cgColor
                    activePillSurfaceView.layer?.borderWidth = 0.0
                    activePillSurfaceView.layer?.borderColor = nil
                    if !hdrDisabled && !theme.prefersLightInk {
                        activePillSurfaceView.layer?.shadowColor = NSColor.black.cgColor
                        activePillSurfaceView.layer?.shadowOpacity = 0.06
                        activePillSurfaceView.layer?.shadowRadius = 3.5
                        activePillSurfaceView.layer?.shadowOffset = CGSize(width: 0, height: -1.5)
                        if activePillSurfaceView.bounds.width > 1, activePillSurfaceView.bounds.height > 1 {
                            let r = activePillSurfaceView.bounds.height * 0.5
                            activePillSurfaceView.layer?.shadowPath = CGPath(roundedRect: activePillSurfaceView.bounds, cornerWidth: r, cornerHeight: r, transform: nil)
                        }
                        showSinglePillLightHairline = true
                    } else {
                        activePillSurfaceView.layer?.shadowOpacity = 0.0
                        activePillSurfaceView.layer?.shadowPath = nil
                    }
                    showSinglePillSDROutline = hdrDisabled
                } else {
                    activePillGlassHost.isHidden = true
                    pillGlassTint = nil
                    activePillSurfaceView.layer?.backgroundColor = (theme.prefersLightInk
                        ? NSColor.white.withAlphaComponent(0.14)
                        : NSColor.white.withAlphaComponent(0.42)).cgColor
                    activePillSurfaceView.layer?.borderWidth = 0.5
                    activePillSurfaceView.layer?.borderColor = (theme.prefersLightInk
                        ? NSColor.white.withAlphaComponent(0.22)
                        : NSColor.black.withAlphaComponent(0.155)).cgColor
                    activePillSurfaceView.layer?.shadowOpacity = 0.0
                    activePillSurfaceView.layer?.shadowPath = nil
                }
            } else if theme.prefersLightInk {
                if hdrDisabled {
                    if isStandalone {
                        pillGlassTint = theme.glassTintColor ?? NSColor(srgbRed: 0.28, green: 0.28, blue: 0.31, alpha: 0.42)
                        activePillSurfaceView.layer?.backgroundColor = NSColor.clear.cgColor
                        activePillSurfaceView.layer?.borderWidth = 0.0
                        activePillSurfaceView.layer?.borderColor = nil
                        activePillSurfaceView.layer?.shadowOpacity = 0.0
                        activePillSurfaceView.layer?.shadowPath = nil
                        showSinglePillSDROutline = true
                    } else {
                        let r = min(1.0, fill.redComponent * 0.45 + 0.22)
                        let g = min(1.0, fill.greenComponent * 0.45 + 0.22)
                        let b = min(1.0, fill.blueComponent * 0.45 + 0.25)
                        pillGlassTint = NSColor(srgbRed: r, green: g, blue: b, alpha: 0.46)
                        activePillSurfaceView.layer?.backgroundColor = NSColor.white.withAlphaComponent(0.14).cgColor
                        activePillSurfaceView.layer?.borderWidth = 0.5
                        activePillSurfaceView.layer?.borderColor = NSColor.white.withAlphaComponent(0.24).cgColor
                        activePillSurfaceView.layer?.shadowColor = NSColor.black.cgColor
                        activePillSurfaceView.layer?.shadowOpacity = 0.28
                        activePillSurfaceView.layer?.shadowRadius = 3.0
                        activePillSurfaceView.layer?.shadowOffset = CGSize(width: 0, height: -1)
                        if activePillSurfaceView.bounds.width > 1, activePillSurfaceView.bounds.height > 1 {
                            let r = activePillSurfaceView.bounds.height * 0.5
                            activePillSurfaceView.layer?.shadowPath = CGPath(roundedRect: activePillSurfaceView.bounds, cornerWidth: r, cornerHeight: r, transform: nil)
                        }
                    }
                } else if isStandalone {
                    pillGlassTint = theme.glassTintColor
                    activePillSurfaceView.layer?.backgroundColor = NSColor.clear.cgColor
                    activePillSurfaceView.layer?.borderWidth = 0.0
                    activePillSurfaceView.layer?.borderColor = nil
                    activePillSurfaceView.layer?.shadowOpacity = 0.0
                    activePillSurfaceView.layer?.shadowPath = nil
                } else {
                    // Lift the active tab pill clearly above the recessed dark tab track on near-black
                    // and dark-colored websites while preserving subtle page-hue harmony.
                    let r = min(1.0, fill.redComponent * 0.45 + 0.34)
                    let g = min(1.0, fill.greenComponent * 0.45 + 0.34)
                    let b = min(1.0, fill.blueComponent * 0.45 + 0.37)
                    pillGlassTint = NSColor(srgbRed: r, green: g, blue: b, alpha: 0.44)
                    activePillSurfaceView.layer?.backgroundColor = NSColor.white.withAlphaComponent(0.08).cgColor
                    activePillSurfaceView.layer?.borderWidth = 0.5
                    activePillSurfaceView.layer?.borderColor = NSColor.white.withAlphaComponent(0.20).cgColor
                    activePillSurfaceView.layer?.shadowColor = NSColor.black.cgColor
                    activePillSurfaceView.layer?.shadowOpacity = 0.24
                    activePillSurfaceView.layer?.shadowRadius = 3.0
                    activePillSurfaceView.layer?.shadowOffset = CGSize(width: 0, height: -1)
                    if activePillSurfaceView.bounds.width > 1, activePillSurfaceView.bounds.height > 1 {
                        let radius = activePillSurfaceView.bounds.height * 0.5
                        activePillSurfaceView.layer?.shadowPath = CGPath(roundedRect: activePillSurfaceView.bounds, cornerWidth: radius, cornerHeight: radius, transform: nil)
                    }
                }
            } else if hdrDisabled {
                if isStandalone {
                    pillGlassTint = theme.glassTintColor ?? NSColor.black.withAlphaComponent(0.065)
                    activePillSurfaceView.layer?.backgroundColor = NSColor.clear.cgColor
                    activePillSurfaceView.layer?.borderWidth = 0.0
                    activePillSurfaceView.layer?.borderColor = nil
                    activePillSurfaceView.layer?.shadowOpacity = 0.0
                    activePillSurfaceView.layer?.shadowPath = nil
                    showSinglePillSDROutline = true
                } else {
                    pillGlassTint = NSColor(
                        srgbRed: fill.redComponent,
                        green: fill.greenComponent,
                        blue: fill.blueComponent,
                        alpha: 0.92
                    )
                    activePillSurfaceView.layer?.backgroundColor = NSColor(
                        srgbRed: fill.redComponent,
                        green: fill.greenComponent,
                        blue: fill.blueComponent,
                        alpha: 0.88
                    ).cgColor
                    activePillSurfaceView.layer?.borderWidth = 0.5
                    activePillSurfaceView.layer?.borderColor = NSColor.black.withAlphaComponent(0.16).cgColor
                    activePillSurfaceView.layer?.shadowOpacity = 0.0
                    activePillSurfaceView.layer?.shadowPath = nil
                }
            } else {
                if isStandalone {
                    pillGlassTint = theme.glassTintColor
                    activePillSurfaceView.layer?.shadowColor = NSColor.black.cgColor
                    activePillSurfaceView.layer?.shadowOpacity = 0.075
                    activePillSurfaceView.layer?.shadowRadius = 4.0
                    activePillSurfaceView.layer?.shadowOffset = CGSize(width: 0, height: -1.5)
                    if activePillSurfaceView.bounds.width > 1, activePillSurfaceView.bounds.height > 1 {
                        let r = activePillSurfaceView.bounds.height * 0.5
                        activePillSurfaceView.layer?.shadowPath = CGPath(roundedRect: activePillSurfaceView.bounds, cornerWidth: r, cornerHeight: r, transform: nil)
                    }
                    showSinglePillLightHairline = true
                } else {
                    pillGlassTint = NSColor(
                        red: fill.redComponent,
                        green: fill.greenComponent,
                        blue: fill.blueComponent,
                        alpha: 0.78,
                        linearExposure: exposure
                    )
                    activePillSurfaceView.layer?.shadowOpacity = 0.0
                    activePillSurfaceView.layer?.shadowPath = nil
                    showSinglePillLightHairline = true
                }
                activePillSurfaceView.layer?.backgroundColor = NSColor.clear.cgColor
                activePillSurfaceView.layer?.borderWidth = 0.0
                activePillSurfaceView.layer?.borderColor = nil
            }
            gv.apply(
                prefersLightInk: theme.prefersLightInk,
                tintColor: pillGlassTint,
                hdrDisabled: hdrDisabled,
                animated: animated
            )
        } else {
            activePillGlassHost.isHidden = false
            activePillSurfaceView.layer?.backgroundColor = fill.withAlphaComponent(0.90).cgColor
            activePillSurfaceView.layer?.borderWidth = 0.0
            activePillSurfaceView.layer?.shadowOpacity = 0.0
            activePillSurfaceView.layer?.shadowPath = nil
        }
        activePillSDROutlineView.layer?.cornerRadius = activePillSurfaceView.layer?.cornerRadius ?? SafariMetrics.tabInnerCornerRadius
        if showSinglePillSDROutline {
            activePillSDROutlineView.apply(enabled: true, isDark: theme.prefersLightInk)
        } else if showSinglePillLightHairline {
            activePillSDROutlineView.isHidden = false
            activePillSDROutlineView.layer?.backgroundColor = NSColor.clear.cgColor
            activePillSDROutlineView.layer?.borderWidth = 0.5
            activePillSDROutlineView.layer?.borderColor = NSColor.black.withAlphaComponent(singleAddressOnlyMode ? 0.065 : 0.12).cgColor
        } else {
            activePillSDROutlineView.apply(enabled: false, isDark: theme.prefersLightInk)
        }
        activePillHoverTintView.layer?.backgroundColor = pillLightInk
            ? NSColor.white.withAlphaComponent(0.06).cgColor
            : NSColor.black.withAlphaComponent(0.042).cgColor
        let hoverRadius = max(0, (activePillSurfaceView.layer?.cornerRadius ?? SafariMetrics.tabInnerCornerRadius) - 1.0)
        activePillHoverTintView.layer?.cornerRadius = hoverRadius
        if items.first(where: { $0.isActive })?.isSelected == true {
            activePillSurfaceView.layer?.borderWidth = 1.5
            activePillSurfaceView.layer?.borderColor = NSColor.controlAccentColor.withAlphaComponent(0.75).cgColor
        }
        CATransaction.commit()

        if activeFavicon != nil && !activeIsStartPage {
            centeredFaviconBadge.layer?.backgroundColor = NSColor.clear.cgColor
        }

        hdrHighlightView.isLightInkOnDark = pillLightInk
        hdrHighlightView.accentTintColor = theme.sampledColor
        hdrHighlightView.updateHDRColors()
        if singleAddressOnlyMode && !isPrivateMode {
            hdrHighlightView.isHidden = true
        }

        let isPlaceholderMode = activeIsStartPage || isTabOverviewActive
        let doneEnabled = distractionHiddenSessionCount > 0
        let controlsChanged = (lastAppliedControlsInk != pillLightInk)
            || (lastAppliedControlsPlaceholderState != isPlaceholderMode)
            || (lastAppliedControlsDoneEnabled != doneEnabled)
            || isEditingAddress
            || isDistractionControlActive
        if controlsChanged {
            lastAppliedControlsInk = pillLightInk
            lastAppliedControlsPlaceholderState = isPlaceholderMode
            lastAppliedControlsDoneEnabled = doneEnabled

            if isPlaceholderMode {
                let phInk = placeholderSecondaryInk()
                activeDisplayLabel.textColor = phInk
                centeredFaviconView.contentTintColor = phInk
            } else {
                if activeFavicon == nil {
                    centeredFaviconView.contentTintColor = placeholderSecondaryInk()
                }
                activeDisplayLabel.textColor = pillLightInk
                    ? NSColor.white.withAlphaComponent(0.96)
                    : NSColor(srgbRed: 0.30, green: 0.30, blue: 0.30, alpha: 1.0)
            }
            if isEditingAddress {
                addressTextField.textColor = pillLightInk ? NSColor.white.withAlphaComponent(0.96) : theme.primaryInkColor
                addressTextField.placeholderAttributedString = NSAttributedString(
                    string: "Search or enter website name",
                    attributes: [
                        .font: NSFont.systemFont(ofSize: 13.0, weight: .regular),
                        .foregroundColor: placeholderSecondaryInk()
                    ]
                )
                syncAddressFieldSelectionAppearance()
                updateEditingIcon(for: addressTextField.stringValue)
            }

            if pillLightInk {
                hoverReloadButton.normalTintColor = NSColor.white.withAlphaComponent(0.74)
                hoverReloadButton.hoverTintColor = NSColor.white.withAlphaComponent(0.98)
                pageMenuButton.normalTintColor = NSColor.white.withAlphaComponent(0.74)
                pageMenuButton.hoverTintColor = NSColor.white.withAlphaComponent(0.98)
                if isDistractionControlActive {
                    distractionIconView.contentTintColor = NSColor.white.withAlphaComponent(0.84)
                    distractionStatusLabel.textColor = NSColor.white.withAlphaComponent(0.58)
                    distractionCancelButton.normalTintColor = NSColor.white.withAlphaComponent(0.84)
                    distractionCancelButton.hoverTintColor = NSColor.white.withAlphaComponent(1.0)
                    distractionDoneButton.normalTintColor = NSColor.white.withAlphaComponent(doneEnabled ? 0.86 : 0.28)
                    distractionDoneButton.hoverTintColor = NSColor.white.withAlphaComponent(doneEnabled ? 1.0 : 0.28)
                }
            } else {
                hoverReloadButton.normalTintColor = NSColor(srgbRed: 0.34, green: 0.34, blue: 0.37, alpha: 0.80)
                hoverReloadButton.hoverTintColor = NSColor(srgbRed: 0.08, green: 0.08, blue: 0.10, alpha: 0.96)
                pageMenuButton.normalTintColor = NSColor(srgbRed: 0.34, green: 0.34, blue: 0.37, alpha: 0.80)
                pageMenuButton.hoverTintColor = NSColor(srgbRed: 0.08, green: 0.08, blue: 0.10, alpha: 0.96)
                if isDistractionControlActive {
                    distractionIconView.contentTintColor = NSColor(srgbRed: 0.24, green: 0.24, blue: 0.27, alpha: 0.88)
                    distractionStatusLabel.textColor = NSColor(srgbRed: 0.46, green: 0.46, blue: 0.49, alpha: 1.0)
                    distractionCancelButton.normalTintColor = NSColor(srgbRed: 0.16, green: 0.16, blue: 0.19, alpha: 0.86)
                    distractionCancelButton.hoverTintColor = NSColor(srgbRed: 0.04, green: 0.04, blue: 0.06, alpha: 1.0)
                    distractionDoneButton.normalTintColor = NSColor(srgbRed: 0.16, green: 0.16, blue: 0.19, alpha: doneEnabled ? 0.86 : 0.28)
                    distractionDoneButton.hoverTintColor = NSColor(srgbRed: 0.04, green: 0.04, blue: 0.06, alpha: doneEnabled ? 1.0 : 0.28)
                }
            }
            activeCloseButton.isDark = pillLightInk
        }

        for v in inactiveTabViews {
            v.applyTheme(theme)
        }
        activeClosingGhostView?.applyTheme(theme)
        for sep in separatorViewsByKey.values {
            sep.layer?.backgroundColor = theme.tabDividerColor.cgColor
        }
    }

    // MARK: - Actions & NSTextFieldDelegate

    @objc private func reloadClicked() {
        if !activeIsLoading && !activeTabID.isEmpty && !activeIsStartPage {
            beginImmediateReloadFeedback(forTabID: activeTabID)
        }
        onReloadOrStop?()
    }
    @objc private func activeCloseClicked() {
        if isEditingAddress {
            endAddressEditing(restoreURL: false)
            window?.makeFirstResponder(nil)
        }
        captureHoverCloseLockIfApplicable()
        onCloseTab?(activeTabID)
    }
    @objc private func audioButtonClicked() {
        guard !activeTabID.isEmpty else { return }
        onToggleTabMute?(activeTabID)
    }

    @objc private func pageMenuClicked() {
        onShowPageMenu?(pageMenuButton)
    }

    @objc private func distractionCancelClicked() {
        onDistractionControlCancel?()
    }

    @objc private func distractionDoneClicked() {
        onDistractionControlDone?()
    }

    private func restoreSharedFieldEditor(_ editor: NSTextView) {
        editor.appearance = nil
        editor.insertionPointColor = .textInsertionPointColor
        editor.selectedTextAttributes = [
            .backgroundColor: NSColor.selectedTextBackgroundColor,
            .foregroundColor: NSColor.selectedTextColor
        ]
    }

    private func syncAddressFieldSelectionAppearance() {
        let pillLightInk = activePillPrefersLightInk
        let targetAppearance = NSAppearance(named: pillLightInk ? .darkAqua : .aqua)
        if addressTextField.appearance?.name != targetAppearance?.name {
            addressTextField.appearance = targetAppearance
        }
        if let editor = addressTextField.currentEditor() as? NSTextView {
            if editor.appearance?.name != targetAppearance?.name {
                editor.appearance = targetAppearance
            }
            editor.isAutomaticTextCompletionEnabled = false
            if #available(macOS 14.0, *) {
                editor.inlinePredictionType = .no
            }
            editor.insertionPointColor = pillLightInk ? NSColor.white : NSColor.black
            let accent = NSColor.controlAccentColor.usingColorSpace(.sRGB)
                ?? NSColor(srgbRed: 0.0, green: 0.478, blue: 1.0, alpha: 1.0)
            let selBg: NSColor = pillLightInk
                ? accent.withAlphaComponent(0.58)
                : accent.withAlphaComponent(0.28)
            let selFg: NSColor = pillLightInk
                ? NSColor.white
                : NSColor(srgbRed: 0.06, green: 0.06, blue: 0.08, alpha: 1.0)
            editor.selectedTextAttributes = [
                .backgroundColor: selBg,
                .foregroundColor: selFg
            ]
        }
    }

    func controlTextDidBeginEditing(_ obj: Notification) {
        syncAddressFieldSelectionAppearance()
    }

    struct InlineCompletionResult: Equatable {
        let displayText: String
        let selectedRange: NSRange
    }

    static func resolveInlineCompletion(
        typedQuery: String,
        suggestionText: String,
        allowReplaceNonPrefix: Bool
    ) -> InlineCompletionResult? {
        guard !typedQuery.isEmpty, !suggestionText.isEmpty else { return nil }
        if let matchRange = suggestionText.range(of: typedQuery, options: [.anchored, .caseInsensitive]) {
            let suffix = String(suggestionText[matchRange.upperBound...])
            let display = typedQuery + suffix
            let typedLen = (typedQuery as NSString).length
            let suffixLen = (suffix as NSString).length
            return InlineCompletionResult(
                displayText: display,
                selectedRange: NSRange(location: typedLen, length: suffixLen)
            )
        }
        guard allowReplaceNonPrefix else { return nil }
        let fullLen = (suggestionText as NSString).length
        return InlineCompletionResult(
            displayText: suggestionText,
            selectedRange: NSRange(location: fullLen, length: 0)
        )
    }

    func applyHighlightedSuggestionCompletion(_ suggestionText: String?, isExplicitSelection: Bool) {
        guard isEditingAddress else { return }
        if !isExplicitSelection && suppressAutoInlineCompletion {
            return
        }
        if let editor = addressTextField.currentEditor() as? NSTextView {
            if editor.hasMarkedText() {
                return
            }
            if !isExplicitSelection {
                let typedLen = (lastUserTypedQuery as NSString).length
                let sel = editor.selectedRange
                if sel.location < typedLen {
                    return
                }
            }
        }
        guard let suggestionText, !suggestionText.isEmpty else { return }
        guard let resolved = Self.resolveInlineCompletion(
            typedQuery: lastUserTypedQuery,
            suggestionText: suggestionText,
            allowReplaceNonPrefix: isExplicitSelection
        ) else {
            return
        }

        isApplyingInlineCompletion = true
        defer { isApplyingInlineCompletion = false }

        if addressTextField.stringValue != resolved.displayText {
            addressTextField.stringValue = resolved.displayText
        }
        if let editor = addressTextField.currentEditor() as? NSTextView {
            if editor.string != resolved.displayText {
                editor.string = resolved.displayText
            }
            editor.selectedRange = resolved.selectedRange
        }
        updateEditingIcon(for: resolved.displayText)
    }

    func controlTextDidChange(_ obj: Notification) {
        guard isEditingAddress, !isApplyingInlineCompletion else { return }
        let newText = addressTextField.stringValue
        if newText.count > lastUserTypedQuery.count {
            suppressAutoInlineCompletion = false
        }
        lastUserTypedQuery = newText
        updateEditingIcon(for: newText)
        onAddressQueryChanged?(newText)
    }

    func control(_ control: NSControl, textView: NSTextView, doCommandBy commandSelector: Selector) -> Bool {
        if commandSelector == #selector(NSResponder.deleteBackward(_:))
            || commandSelector == #selector(NSResponder.deleteForward(_:))
            || commandSelector == #selector(NSResponder.deleteWordBackward(_:))
            || commandSelector == #selector(NSResponder.deleteToBeginningOfLine(_:)) {
            suppressAutoInlineCompletion = true
            return false
        }
        if commandSelector == #selector(NSResponder.moveDown(_:)) {
            onMoveSelection?(1)
            return true
        }
        if commandSelector == #selector(NSResponder.moveUp(_:)) {
            onMoveSelection?(-1)
            return true
        }
        if commandSelector == #selector(NSResponder.insertNewline(_:)) {
            if onCommitSelectedSuggestion?() == true {
                endAddressEditing(restoreURL: false)
                window?.makeFirstResponder(nil)
                return true
            }
            let submitted = addressTextField.stringValue
            endAddressEditing(restoreURL: false)
            window?.makeFirstResponder(nil)
            onSubmitURLString?(submitted)
            return true
        }
        if commandSelector == #selector(NSResponder.cancelOperation(_:)) {
            // Exact Safari 2-stage Esc (`09_addr_unfocus.png`): first Esc closes the Favorites/Suggestions
            // popover while keeping focus in the address bar; second Esc exits address editing.
            if onDismissPopoverOnly?() == true {
                return true
            }
            endAddressEditing(restoreURL: true)
            window?.makeFirstResponder(nil)
            return true
        }
        return false
    }

    func controlTextDidEndEditing(_ obj: Notification) {
        // The window's field editor is shared by every text field: hand it back without the pill's dark appearance
        // and colours, or the next field (Find on Page) drew white text on its light background.
        if let editor = obj.userInfo?["NSFieldEditor"] as? NSTextView {
            restoreSharedFieldEditor(editor)
        }
        guard !isFocusingAddressBar else { return }
        endAddressEditing(restoreURL: true)
    }
}

// MARK: - Helper Views

private final class FlippedTrackHostView: NSView {
    override var isFlipped: Bool { true }
    override var mouseDownCanMoveWindow: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
}

private final class PassthroughTrackView: NSView {
    override var mouseDownCanMoveWindow: Bool { false }
    override func hitTest(_ point: NSPoint) -> NSView? { nil }
}

private final class FlippedActivePillView: NSView {
    var onMouseDown: ((NSEvent) -> Void)?
    var interactiveControlsProvider: (() -> [NSView])?
    override var isFlipped: Bool { true }
    override var mouseDownCanMoveWindow: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    override func hitTest(_ point: NSPoint) -> NSView? {
        guard !isHidden, let sup = superview else { return nil }
        let local = convert(point, from: sup)
        guard bounds.contains(local) else { return nil }
        if let controls = interactiveControlsProvider?() {
            for control in controls where !control.isHidden {
                if let hit = control.hitTest(local) {
                    return hit
                }
            }
        }
        return self
    }

    override func mouseDown(with event: NSEvent) {
        onMouseDown?(event)
    }
}

/// Exact Safarium compact tab close glyph: `12.5 pt` filled circle with `6 pt` heavy `xmark`, ZERO hover box!
private final class CompactTabCloseButton: NSView {
    var onClick: (() -> Void)?
    var isDark: Bool = false { didSet { needsDisplay = true } }
    private var isHovered: Bool = false { didSet { if oldValue != isHovered { needsDisplay = true } } }
    private var trackingRef: NSTrackingArea?

    override var isFlipped: Bool { true }
    override var mouseDownCanMoveWindow: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let trackingRef { removeTrackingArea(trackingRef) }
        let area = NSTrackingArea(rect: bounds, options: [.mouseEnteredAndExited, .activeAlways, .inVisibleRect], owner: self, userInfo: nil)
        addTrackingArea(area)
        trackingRef = area
    }

    override func mouseEntered(with event: NSEvent) { isHovered = true }
    override func mouseExited(with event: NSEvent) { isHovered = false }
    override func mouseDown(with event: NSEvent) {}

    override func mouseUp(with event: NSEvent) {
        if bounds.contains(convert(event.locationInWindow, from: nil)) {
            onClick?()
        }
    }

    override func draw(_ dirtyRect: NSRect) {
        let d: CGFloat = 12.5
        let circle = NSRect(x: (bounds.width - d) * 0.5, y: (bounds.height - d) * 0.5, width: d, height: d)
        let circleColor = isDark
            ? NSColor(white: 0.92, alpha: isHovered ? 1.0 : 0.90)
            : NSColor(white: 0.11, alpha: isHovered ? 1.0 : 0.90)
        circleColor.setFill()
        NSBezierPath(ovalIn: circle).fill()

        let base = AssetLoader.shared.symbol(named: "xmark", pointSize: 6.0, weight: .heavy)
        let xImg = NSImage(size: base.size, flipped: false) { r in
            base.draw(in: r)
            (self.isDark ? NSColor.black : NSColor.white).set()
            r.fill(using: .sourceAtop)
            return true
        }
        let sz = xImg.size
        xImg.draw(in: NSRect(x: circle.midX - sz.width * 0.5, y: circle.midY - sz.height * 0.5, width: sz.width, height: sz.height))
    }
}

/// 1:1 port of `SafariumTabItemView` in Compact style (`SafariumTabBarView.swift:7–343`):
/// - Pill hover fill (`white 0.08` dark / `black 0.06` light, `r = height * 0.5`)
/// - Exact `12.5 pt` dark-circle `xmark` close button strictly on LEFT (`x = 8 pt`), visible on hover
/// - Centered `15 pt` favicon + `6 pt` gap + `13 pt` regular title
/// - Supports click-to-activate, middle-click-to-close, and horizontal drag-to-reorder!
private final class CompactInactiveTabView: NSView {
    let tabID: String
    var onSelect: (() -> Void)?
    var onClose: (() -> Void)?
    var onToggleMute: (() -> Void)?
    var onHoverChanged: ((Bool) -> Void)?
    var onMouseDownTrack: ((NSEvent) -> Void)?
    var isDraggingElevated: Bool = false {
        didSet {
            if oldValue != isDraggingElevated {
                needsDisplay = true
            }
        }
    }

    private var title: String = ""
    private var url: URL?
    private var favicon: NSImage?
    private var isLoading: Bool = false
    private var progress: Double = 1.0
    private var totalTabCount: Int = 2
    private var isPinned: Bool = false
    private var audio: TabAudioState = .none
    private var isSelected: Bool = false
    private var theme: AdaptiveChromeTheme = .defaultLight
    private var isAudioHovered = false { didSet { if oldValue != isAudioHovered { needsDisplay = true } } }
    private var audioMouseDown = false

    private var isTabHovered = false { didSet { if oldValue != isTabHovered { needsDisplay = true } } }
    private var isCloseHovered = false { didSet { if oldValue != isCloseHovered { needsDisplay = true } } }
    private var springLoadHighlight: NSSpringLoadingHighlight = .none {
        didSet { if oldValue != springLoadHighlight { needsDisplay = true } }
    }
    private var trackingRef: NSTrackingArea?
    private var closeMouseDown = false

    func setSpringLoadHighlight(_ highlight: NSSpringLoadingHighlight) {
        springLoadHighlight = highlight
    }

    override var isFlipped: Bool { true }
    override var mouseDownCanMoveWindow: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    init(tabID: String) {
        self.tabID = tabID
        super.init(frame: .zero)
        wantsLayer = true
        // Clip cleanly to the slot capsule during animated width contraction so long titles never bleed into neighbors.
        layer?.masksToBounds = true
        layer?.cornerRadius = SafariMetrics.tabPillCornerRadius
        layer?.cornerCurve = .continuous
        // Required so AppKit creates real Core Animation `bounds` + `position` animations during
        // `animator().frame` updates instead of snapping custom-drawn inactive tabs at t=0.
        layerContentsRedrawPolicy = .onSetNeedsDisplay
        layerContentsPlacement = .center
    }

    override func setFrameSize(_ newSize: NSSize) {
        let changed = abs(newSize.width - frame.width) > 0.5 || abs(newSize.height - frame.height) > 0.5
        super.setFrameSize(newSize)
        if changed { needsDisplay = true }
    }

    required init?(coder: NSCoder) { fatalError() }

    func configure(title: String, url: URL?, favicon: NSImage?, isLoading: Bool, progress: Double, totalCount: Int, isPinned: Bool = false,
                   audio: TabAudioState = .none, isSelected: Bool = false, theme: AdaptiveChromeTheme) {
        let changed = (self.title != title)
            || (self.audio != audio)
            || (self.isSelected != isSelected)
            || (self.url != url)
            || (self.favicon !== favicon)
            || (self.isLoading != isLoading)
            || (self.isPinned != isPinned)
            || ((self.totalTabCount > 1) != (totalCount > 1))
            || (self.theme.prefersLightInk != theme.prefersLightInk)
            || (self.theme.sampledColor != theme.sampledColor)
        self.title = title
        self.url = url
        self.favicon = favicon
        self.isLoading = isLoading
        self.progress = progress
        self.totalTabCount = totalCount
        self.isPinned = isPinned
        self.audio = audio
        self.isSelected = isSelected
        toolTip = audio == .none ? nil : audio.toolTip
        self.theme = theme
        if changed {
            needsDisplay = true
        }
    }

    func applyTheme(_ theme: AdaptiveChromeTheme) {
        self.theme = theme
        needsDisplay = true
    }

    private var closeRect: NSRect {
        let sz: CGFloat = 15.0
        return NSRect(x: 8.0, y: (bounds.height - sz) * 0.5, width: sz, height: sz)
    }

    private var isFaviconOnly: Bool {
        isPinned || bounds.width < SafariMetrics.inactiveTabFaviconOnlyThreshold
    }

    /// The speaker's hit and draw rect: at the trailing edge, or in place of the favicon on a narrow/pinned tab.
    private var audioRect: NSRect? {
        guard audio != .none else { return nil }
        let sz: CGFloat = 16.0
        if isFaviconOnly {
            if showsCloseButton && bounds.width < 52.0 { return nil }
            let x = max(showsCloseButton ? 26.0 : 0.0, (bounds.width - sz) * 0.5)
            return NSRect(x: x, y: (bounds.height - sz) * 0.5, width: sz, height: sz)
        }
        return NSRect(x: bounds.width - 10.0 - sz, y: (bounds.height - sz) * 0.5, width: sz, height: sz)
    }

    private func drawAudioGlyph(in rect: NSRect) {
        let sym = AssetLoader.shared.symbol(named: audio.symbolName, pointSize: 12.0, weight: .medium)
        let ink = isAudioHovered ? theme.primaryInkColor : theme.secondaryInkColor
        let tinted = NSImage(size: sym.size, flipped: false) { r in
            sym.draw(in: r)
            ink.set()
            r.fill(using: .sourceAtop)
            return true
        }
        let sz = tinted.size
        tinted.draw(in: NSRect(x: rect.midX - sz.width * 0.5, y: rect.midY - sz.height * 0.5, width: sz.width, height: sz.height))
    }

    private var showsCloseButton: Bool {
        !isPinned && !isDraggingElevated && isTabHovered && totalTabCount > 1
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let t = trackingRef { removeTrackingArea(t) }
        let area = NSTrackingArea(
            rect: bounds,
            options: [.mouseEnteredAndExited, .mouseMoved, .activeAlways, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(area)
        trackingRef = area
    }

    override func mouseEntered(with event: NSEvent) {
        isTabHovered = true
        updateSubHover(event)
        onHoverChanged?(true)
    }

    override func mouseMoved(with event: NSEvent) {
        updateSubHover(event)
    }

    override func mouseExited(with event: NSEvent) {
        isTabHovered = false
        isCloseHovered = false
        isAudioHovered = false
        onHoverChanged?(false)
    }

    override func viewDidMoveToSuperview() {
        super.viewDidMoveToSuperview()
        if superview == nil {
            clearHoverOnDetach()
        }
    }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        if window == nil {
            clearHoverOnDetach()
        }
    }

    private func clearHoverOnDetach() {
        let wasHovered = isTabHovered || isCloseHovered
        isTabHovered = false
        isCloseHovered = false
        if wasHovered {
            onHoverChanged?(false)
        }
    }

    private func updateSubHover(_ event: NSEvent) {
        let pt = convert(event.locationInWindow, from: nil)
        isCloseHovered = showsCloseButton && closeRect.contains(pt)
        isAudioHovered = audioRect.map { $0.insetBy(dx: -3, dy: -3).contains(pt) } ?? false
    }

    override func mouseDown(with event: NSEvent) {
        let pt = convert(event.locationInWindow, from: nil)
        if showsCloseButton && closeRect.contains(pt) {
            closeMouseDown = true
            return
        }
        closeMouseDown = false
        if let r = audioRect, r.insetBy(dx: -3, dy: -3).contains(pt) {
            audioMouseDown = true
            return
        }
        audioMouseDown = false
        onMouseDownTrack?(event)
    }

    override func mouseUp(with event: NSEvent) {
        let pt = convert(event.locationInWindow, from: nil)
        if closeMouseDown {
            closeMouseDown = false
            if showsCloseButton && closeRect.contains(pt) {
                onClose?()
            }
        }
        if audioMouseDown {
            audioMouseDown = false
            if let r = audioRect, r.insetBy(dx: -3, dy: -3).contains(pt) {
                onToggleMute?()
            }
        }
    }

    override func draw(_ dirtyRect: NSRect) {
        let isDark = theme.prefersLightInk
        let cr = bounds.height * 0.5
        let pillPath = NSBezierPath(roundedRect: bounds, xRadius: cr, yRadius: cr)

        if isDraggingElevated {
            let liftedRect = bounds.insetBy(dx: 2.5, dy: 2.5)
            let liftedPath = NSBezierPath(roundedRect: liftedRect, xRadius: liftedRect.height * 0.5, yRadius: liftedRect.height * 0.5)
            let liftedFill = isDark
                ? NSColor(white: 1.0, alpha: 0.14)
                : NSColor(white: 1.0, alpha: 0.88)
            liftedFill.setFill()
            liftedPath.fill()
            (isDark ? NSColor.white.withAlphaComponent(0.14) : NSColor.black.withAlphaComponent(0.08)).setStroke()
            liftedPath.lineWidth = 0.5
            liftedPath.stroke()
        } else if springLoadHighlight == .emphasized {
            let flashFill = isDark
                ? NSColor(white: 1.0, alpha: 0.16)
                : NSColor(white: 0.0, alpha: 0.12)
            flashFill.setFill()
            pillPath.fill()
        } else if isSelected {
            let r = bounds.insetBy(dx: SafariMetrics.tabInnerInset, dy: SafariMetrics.tabInnerInset)
            let selPath = NSBezierPath(roundedRect: r, xRadius: r.height * 0.5, yRadius: r.height * 0.5)
            NSColor.controlAccentColor.withAlphaComponent(isDark ? 0.28 : 0.16).setFill()
            selPath.fill()
            NSColor.controlAccentColor.withAlphaComponent(isDark ? 0.68 : 0.52).setStroke()
            selPath.lineWidth = 1.0
            selPath.stroke()
        } else if isTabHovered || springLoadHighlight == .standard {
            let hoverFill = isDark
                ? NSColor(white: 1.0, alpha: 0.08)
                : NSColor(white: 0.0, alpha: 0.06)
            hoverFill.setFill()
            if isTabHovered && springLoadHighlight != .standard {
                // The tab hover matches the active tab's inner pill (inset like it inside the slot).
                let r = bounds.insetBy(dx: SafariMetrics.tabInnerInset, dy: SafariMetrics.tabInnerInset)
                NSBezierPath(roundedRect: r, xRadius: r.height * 0.5, yRadius: r.height * 0.5).fill()
            } else {
                pillPath.fill()
            }
        }

        // 1. Exact Safarium compact close glyph (`12.5 pt` filled circle + `6 pt` heavy `xmark`, ZERO hover square)
        if showsCloseButton {
            let d: CGFloat = 12.5
            let circle = NSRect(x: closeRect.midX - d * 0.5, y: closeRect.midY - d * 0.5, width: d, height: d)
            (isDark ? NSColor(white: 0.92, alpha: isCloseHovered ? 1 : 0.9) : NSColor(white: 0.11, alpha: isCloseHovered ? 1 : 0.9)).setFill()
            NSBezierPath(ovalIn: circle).fill()

            let base = AssetLoader.shared.symbol(named: "xmark", pointSize: 6.0, weight: .heavy)
            let xImg = NSImage(size: base.size, flipped: false) { r in
                base.draw(in: r)
                (isDark ? NSColor.black : NSColor.white).set()
                r.fill(using: .sourceAtop)
                return true
            }
            let sz = xImg.size
            xImg.draw(in: NSRect(x: circle.midX - sz.width * 0.5, y: circle.midY - sz.height * 0.5, width: sz.width, height: sz.height))
        }

        // 1b. Pinned inactive tab OR narrow crowded tab (<84 pt, matching Safari `c10_1200`):
        // show ONLY the centered `16 pt` favicon (no garbled truncated title text!).
        if isFaviconOnly {
            if showsCloseButton && bounds.width < 52.0 { return }
            if let r = audioRect {
                drawAudioGlyph(in: r)
                return
            }
            let favSize: CGFloat = 16.0
            let minLeftX: CGFloat = showsCloseButton ? 26.0 : 0.0
            let iconX = max(minLeftX, (bounds.width - favSize) * 0.5)
            let iconRect = NSRect(x: iconX, y: (bounds.height - favSize) * 0.5, width: favSize, height: favSize)
            if iconRect.maxX <= bounds.width - 4.0 {
                let isStart = (url?.scheme == "safarium")
                if let fav = favicon, !isStart {
                    fav.draw(in: iconRect)
                } else {
                    let sym = AssetLoader.shared.symbol(named: isStart ? "star" : "globe", pointSize: 13.5, weight: .regular)
                    let tinted = NSImage(size: sym.size, flipped: false) { r in
                        sym.draw(in: r)
                        self.theme.secondaryInkColor.set()
                        r.fill(using: .sourceAtop)
                        return true
                    }
                    tinted.draw(in: iconRect)
                }
            }
            return
        }

        // 2. Centered Favicon + Title at static position (never shifts on hover; clipped cleanly for the hover close button)
        let leftPad: CGFloat = 10
        let rightPad: CGFloat = audio == .none ? 10 : 30
        if let r = audioRect { drawAudioGlyph(in: r) }
        let availW = max(24, bounds.width - leftPad - rightPad)

        let titleColor = isDark ? NSColor(white: 1.0, alpha: 0.88) : NSColor(white: 54.0 / 255.0, alpha: 1.0)
        let font = NSFont.systemFont(ofSize: 13.0, weight: .regular)
        let pStyle = NSMutableParagraphStyle()
        pStyle.lineBreakMode = .byTruncatingTail
        let attrs: [NSAttributedString.Key: Any] = [
            .font: font,
            .foregroundColor: titleColor,
            .paragraphStyle: pStyle
        ]

        let displayTitle = title.isEmpty ? URLInputNormalizer.displayDomain(for: url) : title
        let nsTitle = NSString(string: displayTitle)
        let titleSz = nsTitle.size(withAttributes: attrs)
        let isStart = (url?.scheme == "safarium")
        let showFavicon = availW > 46
        let favSize: CGFloat = 15.0
        let gap: CGFloat = showFavicon ? 6.0 : 0.0
        let contentW = min(availW, (showFavicon ? (favSize + gap) : 0) + titleSz.width)

        let idealX = (bounds.width - contentW) * 0.5
        let startX = max(leftPad, min(bounds.width - rightPad - contentW, idealX))

        let clipLeft: CGFloat = showsCloseButton ? 28.0 : leftPad
        let clipRight: CGFloat = bounds.width - rightPad
        let clipRect = NSRect(x: clipLeft, y: 0, width: max(0, clipRight - clipLeft), height: bounds.height)

        NSGraphicsContext.current?.saveGraphicsState()
        NSBezierPath.clip(clipRect)

        var textX = startX
        if showFavicon {
            let iconRect = NSRect(x: startX, y: (bounds.height - favSize) * 0.5, width: favSize, height: favSize)
            if !showsCloseButton || startX >= 26.0 {
                if let fav = favicon, !isStart {
                    fav.draw(in: iconRect)
                } else {
                    let symName = isStart ? "star" : "globe"
                    let sym = AssetLoader.shared.symbol(named: symName, pointSize: 13.0, weight: .regular)
                    let tinted = NSImage(size: sym.size, flipped: false) { r in
                        sym.draw(in: r)
                        self.theme.secondaryInkColor.set()
                        r.fill(using: .sourceAtop)
                        return true
                    }
                    tinted.draw(in: iconRect)
                }
            }
            textX += favSize + gap
        }

        let drawTitleW = max(16, (startX + contentW) - textX)
        nsTitle.draw(
            in: NSRect(x: textX, y: (bounds.height - titleSz.height) * 0.5, width: drawTitleW, height: titleSz.height + 2),
            withAttributes: attrs
        )
        NSGraphicsContext.current?.restoreGraphicsState()
    }
}

/// Subtle hover-darkening icon button for Reload & Page Menu inside the active pill (1:1 Safari macOS 27).
private final class HoverablePillIconButton: NSButton {
    override var intrinsicContentSize: NSSize {
        imagePosition == .imageOnly
            ? NSSize(width: NSView.noIntrinsicMetric, height: NSView.noIntrinsicMetric)
            : super.intrinsicContentSize
    }

    var normalTintColor: NSColor = NSColor(srgbRed: 0.34, green: 0.34, blue: 0.37, alpha: 0.80) {
        didSet { syncTint() }
    }
    var hoverTintColor: NSColor = NSColor(srgbRed: 0.08, green: 0.08, blue: 0.10, alpha: 0.96) {
        didSet { syncTint() }
    }
    private var isHovered: Bool = false { didSet { syncTint() } }
    private var trackingRef: NSTrackingArea?

    override var mouseDownCanMoveWindow: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let trackingRef { removeTrackingArea(trackingRef) }
        let area = NSTrackingArea(
            rect: bounds,
            options: [.mouseEnteredAndExited, .activeAlways, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(area)
        trackingRef = area
    }

    override func mouseEntered(with event: NSEvent) { isHovered = true }
    override func mouseExited(with event: NSEvent) { isHovered = false }

    private func syncTint() {
        contentTintColor = isHovered ? hoverTintColor : normalTintColor
    }
}

/// Lightweight snapshot of the departing active tab's rendered content for smooth in-place cross-dissolve.
private struct TabSwitchContentSnapshot {
    let tabID: String
    let domainText: String
    let lineBreakMode: NSLineBreakMode
    let textColor: NSColor
    let iconImage: NSImage?
    let iconTint: NSColor?
    let showsPageMenu: Bool
    let pageMenuTint: NSColor
}

/// Coordination payload for a single smooth tab-switch transition inside `CompactTabAddressBar`.
private struct TabSwitchAnimationPlan {
    let promotedInactiveView: CompactInactiveTabView
    let promotedStartSlotFrame: NSRect
    let departingTabID: String
    let departingSnapshot: TabSwitchContentSnapshot?
    let departingStartPillFrame: NSRect
}

/// 100%-transparent, synchronously drawn (`draw(_:)`) content overlay mirroring `activePillSurfaceView`'s exact
/// centered favicon + domain + trailing page menu geometry so the layer backing store is ready on frame 0
/// (zero AppKit `NSTextField` lazy rasterization delay and zero blank pill frames during tab-switch glide).
private final class TabSwitchActiveContentOverlay: NSView {
    private let domainText: String
    private let lineBreakMode: NSLineBreakMode
    private let textColor: NSColor
    private let iconImage: NSImage?
    private let iconTint: NSColor?
    private let showsPageMenu: Bool
    private let pageMenuIcon: NSImage
    private let pageMenuTint: NSColor
    private let leadingInset: CGFloat?
    private let trailingInset: CGFloat?

    override var isFlipped: Bool { true }
    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    init(
        frame frameRect: NSRect,
        domainText: String,
        lineBreakMode: NSLineBreakMode,
        textColor: NSColor,
        iconImage: NSImage?,
        iconTint: NSColor?,
        showsPageMenu: Bool,
        pageMenuIcon: NSImage,
        pageMenuTint: NSColor,
        leadingInset: CGFloat? = nil,
        trailingInset: CGFloat? = nil
    ) {
        self.leadingInset = leadingInset
        self.trailingInset = trailingInset
        self.domainText = domainText
        self.lineBreakMode = lineBreakMode
        self.textColor = textColor
        self.iconImage = iconImage
        self.iconTint = iconTint
        self.showsPageMenu = showsPageMenu
        self.pageMenuIcon = pageMenuIcon
        self.pageMenuTint = pageMenuTint
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.masksToBounds = true
        layer?.cornerRadius = frameRect.height * 0.5
        layer?.cornerCurve = .continuous
        layer?.backgroundColor = NSColor.clear.cgColor
        layerContentsRedrawPolicy = .onSetNeedsDisplay
        layerContentsPlacement = .center
    }

    required init?(coder: NSCoder) { fatalError() }

    override func setFrameSize(_ newSize: NSSize) {
        let changed = abs(newSize.width - frame.width) > 0.5 || abs(newSize.height - frame.height) > 0.5
        super.setFrameSize(newSize)
        layer?.cornerRadius = newSize.height * 0.5
        if changed { needsDisplay = true }
    }

    override func draw(_ dirtyRect: NSRect) {
        let w = bounds.width
        let h = bounds.height
        guard w > 24, h > 8 else { return }

        let leadingPad: CGFloat = leadingInset ?? 10.0
        let trailingPad: CGFloat = trailingInset ?? (showsPageMenu ? 34.0 : 12.0)
        let clipW = max(0.0, w - leadingPad - trailingPad)

        let font = NSFont.systemFont(ofSize: 13.0, weight: .regular)
        let pStyle = NSMutableParagraphStyle()
        pStyle.lineBreakMode = lineBreakMode
        let attrs: [NSAttributedString.Key: Any] = [
            .font: font,
            .foregroundColor: textColor,
            .paragraphStyle: pStyle
        ]

        let nsText = NSString(string: domainText)
        let textSz = nsText.size(withAttributes: attrs)
        let iconSize = SafariMetrics.fieldIconSize
        let hasIcon = (iconImage != nil)
        let gap: CGFloat = hasIcon ? 6.0 : 0.0
        let contentW = min(clipW, (hasIcon ? iconSize + gap : 0.0) + textSz.width)

        let idealStart = (w - contentW) * 0.5
        let startX = max(leadingPad, min(w - trailingPad - contentW, idealStart))

        NSGraphicsContext.current?.saveGraphicsState()
        NSBezierPath.clip(NSRect(x: leadingPad, y: 0, width: clipW, height: h))

        var textX = startX
        if let img = iconImage {
            let iconRect = NSRect(x: startX, y: (h - iconSize) * 0.5, width: iconSize, height: iconSize)
            if let tint = iconTint {
                let tinted = NSImage(size: img.size, flipped: false) { r in
                    img.draw(in: r)
                    tint.set()
                    r.fill(using: .sourceAtop)
                    return true
                }
                tinted.draw(in: iconRect)
            } else {
                img.draw(in: iconRect)
            }
            textX += iconSize + gap
        }

        let availTextW = max(0.0, (leadingPad + clipW) - textX)
        if availTextW > 4.0 && !domainText.isEmpty {
            let textRect = NSRect(
                x: textX,
                y: round((h - textSz.height) * 0.5) - 0.5,
                width: availTextW,
                height: textSz.height + 1.0
            )
            nsText.draw(with: textRect, options: [.usesLineFragmentOrigin, .truncatesLastVisibleLine], attributes: attrs)
        }
        NSGraphicsContext.current?.restoreGraphicsState()

        if showsPageMenu {
            let sz = pageMenuIcon.size
            let menuCenterX = w - 11.0 - 9.0
            let menuRect = NSRect(
                x: round(menuCenterX - sz.width * 0.5),
                y: round((h - sz.height) * 0.5),
                width: sz.width,
                height: sz.height
            )
            let tintedMenu = NSImage(size: sz, flipped: false) { r in
                self.pageMenuIcon.draw(in: r)
                self.pageMenuTint.set()
                r.fill(using: .sourceAtop)
                return true
            }
            tintedMenu.draw(in: menuRect)
        }
    }

    /// Opacity 0 -> 1 starting `delay` after the transaction COMMITS. The delay lives inside a group whose own
    /// begin time CA stamps at commit, so main-thread work between building the switch and committing it
    /// (often 20-40 ms) cannot eat the delay and overlap the incoming content with the outgoing content.
    static func delayedFadeIn(delay: TimeInterval, duration: TimeInterval) -> CAAnimation {
        let fade = CABasicAnimation(keyPath: "opacity")
        fade.fromValue = 0.0
        fade.toValue = 1.0
        fade.beginTime = delay
        fade.duration = duration
        fade.fillMode = .backwards
        fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
        let group = CAAnimationGroup()
        group.preferFullRefreshRate()
        group.animations = [fade]
        group.duration = delay + duration
        group.fillMode = .backwards
        return group
    }

    func animateFadeIn(delay: TimeInterval, duration: TimeInterval) {
        if let rootLayer = layer {
            rootLayer.opacity = 1.0
            rootLayer.add(Self.delayedFadeIn(delay: delay, duration: duration), forKey: "arrivingContentFadeIn")
        }
    }

    func animateFadeOut(duration: TimeInterval) {
        if let rootLayer = layer {
            let fade = CABasicAnimation(keyPath: "opacity")
            fade.preferFullRefreshRate()
            fade.fromValue = 1.0
            fade.toValue = 0.0
            fade.duration = duration
            fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
            fade.fillMode = .forwards
            fade.isRemovedOnCompletion = false
            rootLayer.opacity = 0.0
            rootLayer.add(fade, forKey: "departingContentFadeOut")
        }
    }
}

/// 1:1 macOS 27 Safari focus ring overlay:
/// - Unclipped (`layer.masksToBounds = false`) overlay sitting above the tab track
/// - Soft macOS focus blue (`NSColor.controlAccentColor.withAlphaComponent(0.62)`)
/// - On focus-in: subtle beat after text/icon glide begins, expanded outer halo contracts cleanly onto
///   the capsule perimeter over `0.18s` (`controlPoints(0.22, 1.0, 0.36, 1.0)`)
/// - On unfocus: crisp `0.10s` `.easeOut` opacity fade
private final class SafariFocusRingOverlayView: NSView {
    private let ringLayer = CAShapeLayer()
    private var lastFrame: NSRect = .zero
    private var lastLineWidth: CGFloat = 3.4
    private var isRingVisible: Bool = false
    private var activeAppearDelayEnd: CFTimeInterval = 0
    private var activeAppearEndTime: CFTimeInterval = 0

    var isVisibleState: Bool { isRingVisible }

    override var isFlipped: Bool { true }
    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.masksToBounds = false
        ringLayer.fillColor = nil
        ringLayer.lineWidth = 3.4
        ringLayer.opacity = 0
        layer?.addSublayer(ringLayer)
    }

    required init?(coder: NSCoder) { fatalError() }

    func setFocusRing(
        frame f: NSRect,
        lineWidth: CGFloat = 3.4,
        visible: Bool,
        animated: Bool,
        delay: CFTimeInterval = 0.0
    ) {
        guard f.width > 10, f.height > 10 else { return }
        let tightPath = CGPath(roundedRect: f, cornerWidth: f.height * 0.5, cornerHeight: f.height * 0.5, transform: nil)
        let expandedRect = f.insetBy(dx: -6.0, dy: -5.0)
        let loosePath = CGPath(roundedRect: expandedRect, cornerWidth: expandedRect.height * 0.5, cornerHeight: expandedRect.height * 0.5, transform: nil)

        let ringColor = NSColor.controlAccentColor.withAlphaComponent(0.58).cgColor
        ringLayer.strokeColor = ringColor

        let hostNow = CACurrentMediaTime()
        let geometryUnchanged = abs(f.minX - lastFrame.minX) < 0.5
            && abs(f.minY - lastFrame.minY) < 0.5
            && abs(f.width - lastFrame.width) < 0.5
            && abs(f.height - lastFrame.height) < 0.5
            && abs(lineWidth - lastLineWidth) < 0.1

        // Never let routine non-animated layout/title passes clobber an in-flight delayed focus halo contraction!
        if visible && isRingVisible && !animated,
           hostNow < activeAppearEndTime,
           ringLayer.animation(forKey: "safariFocusRing") != nil {
            if geometryUnchanged {
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                ringLayer.frame = bounds
                CATransaction.commit()
                return
            } else if hostNow < activeAppearDelayEnd {
                // Geometry shifted while still waiting in the pre-start delay: retarget paths keeping remaining delay.
                let remainingDelay = max(0.0, activeAppearDelayEnd - hostNow)
                lastFrame = f
                lastLineWidth = lineWidth
                scheduleAppearAnimation(tightPath: tightPath, loosePath: loosePath, lineWidth: lineWidth, delay: remainingDelay, hostNow: hostNow)
                return
            }
        }

        let stateChanged = (visible != isRingVisible)
        lastFrame = f
        lastLineWidth = lineWidth
        isRingVisible = visible

        if animated && stateChanged {
            ringLayer.removeAnimation(forKey: "safariFocusRing")
            if visible {
                scheduleAppearAnimation(tightPath: tightPath, loosePath: loosePath, lineWidth: lineWidth, delay: delay, hostNow: hostNow)
            } else {
                activeAppearDelayEnd = 0
                activeAppearEndTime = 0
                let opacityAnim = CABasicAnimation(keyPath: "opacity")
                opacityAnim.preferFullRefreshRate()
                opacityAnim.fromValue = ringLayer.presentation()?.opacity ?? 1.0
                opacityAnim.toValue = 0.0
                opacityAnim.duration = 0.14
                opacityAnim.timingFunction = CAMediaTimingFunction(name: .easeOut)

                CATransaction.begin()
                CATransaction.setDisableActions(true)
                ringLayer.frame = bounds
                ringLayer.path = tightPath
                ringLayer.lineWidth = lineWidth
                ringLayer.opacity = 0.0
                ringLayer.add(opacityAnim, forKey: "safariFocusRing")
                CATransaction.commit()
            }
        } else {
            activeAppearDelayEnd = 0
            activeAppearEndTime = 0
            ringLayer.removeAnimation(forKey: "safariFocusRing")
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            ringLayer.frame = bounds
            ringLayer.path = tightPath
            ringLayer.lineWidth = lineWidth
            ringLayer.opacity = visible ? 1.0 : 0.0
            CATransaction.commit()
        }
    }

    private func scheduleAppearAnimation(
        tightPath: CGPath,
        loosePath: CGPath,
        lineWidth: CGFloat,
        delay: CFTimeInterval,
        hostNow: CFTimeInterval
    ) {
        // Exact macOS 27.3 Safari (`08_addr_focus.png`): ~180ms critically damped tighten.
        let animDuration: CFTimeInterval = MotionPreference.reduced ? 0.0 : 0.18
        if animDuration <= 0.001 {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            ringLayer.frame = bounds
            ringLayer.path = tightPath
            ringLayer.lineWidth = lineWidth
            ringLayer.opacity = 1.0
            CATransaction.commit()
            return
        }
        activeAppearDelayEnd = hostNow + max(0.0, delay)
        activeAppearEndTime = activeAppearDelayEnd + animDuration

        let pathAnim = CABasicAnimation(keyPath: "path")
        pathAnim.preferFullRefreshRate()
        pathAnim.fromValue = loosePath
        pathAnim.toValue = tightPath
        pathAnim.duration = animDuration
        pathAnim.fillMode = .backwards

        let widthAnim = CABasicAnimation(keyPath: "lineWidth")
        widthAnim.preferFullRefreshRate()
        widthAnim.fromValue = lineWidth + 1.6
        widthAnim.toValue = lineWidth
        widthAnim.duration = animDuration
        widthAnim.fillMode = .backwards

        let opacityAnim = CABasicAnimation(keyPath: "opacity")
        opacityAnim.preferFullRefreshRate()
        opacityAnim.fromValue = 0.0
        opacityAnim.toValue = 1.0
        opacityAnim.duration = animDuration
        opacityAnim.fillMode = .backwards

        let group = CAAnimationGroup()
        group.animations = [pathAnim, widthAnim, opacityAnim]
        group.duration = animDuration
        group.timingFunction = SafariMetrics.tabReflowTimingFunction()
        group.fillMode = .backwards

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        ringLayer.frame = bounds
        ringLayer.path = tightPath
        ringLayer.lineWidth = lineWidth
        ringLayer.opacity = 1.0
        if delay > 0.001 {
            let layerNow = ringLayer.convertTime(hostNow, from: nil)
            group.beginTime = layerNow + delay
        }
        ringLayer.add(group, forKey: "safariFocusRing")
        CATransaction.commit()
    }

    var modelOpacityForTesting: Float { ringLayer.opacity }
    var hasActiveAnimationForTesting: Bool { ringLayer.animation(forKey: "safariFocusRing") != nil }

    var scheduledAnimationDelayForTesting: CFTimeInterval? {
        guard let anim = ringLayer.animation(forKey: "safariFocusRing") else { return nil }
        guard anim.beginTime > 0 else { return 0.0 }
        let now = ringLayer.convertTime(CACurrentMediaTime(), from: nil)
        return max(0.0, anim.beginTime - now)
    }
}
