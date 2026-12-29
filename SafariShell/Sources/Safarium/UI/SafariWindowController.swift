import AppKit
import BrowserCore
import SwiftUI
import ImageIO
import Darwin
import LocalAuthentication
import OpenDirectory
import UniformTypeIdentifiers

/// Native macOS 27.3 Safari `NSWindow` with attached unified `NSToolbar` (`toolbarStyle = .unified`)
/// so AppKit natively renders macOS 27 Tahoe's glossy 3D 16pt traffic light orbs at `(18, 18), (41, 18), (64, 18)`
/// (`23 pt` pitch), exact `52.0 pt` unified titlebar chrome, and artifact-free `26 pt` continuous corners.
final class SafariWindow: NSWindow, NSDraggingDestination {
    var onDropURL: ((URL, Bool) -> Void)?
    var onPerformKeyEquivalent: ((NSEvent) -> Bool)?
    var allowUnconstrainedFullScreenFrame: Bool = false

    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { true }

    override func constrainFrameRect(_ frameRect: NSRect, to screen: NSScreen?) -> NSRect {
        if allowUnconstrainedFullScreenFrame {
            return frameRect
        }
        return super.constrainFrameRect(frameRect, to: screen)
    }

    override func performKeyEquivalent(with event: NSEvent) -> Bool {
        if onPerformKeyEquivalent?(event) == true {
            return true
        }
        return super.performKeyEquivalent(with: event)
    }

    func draggingEntered(_ sender: NSDraggingInfo) -> NSDragOperation {
        return Self.extractDroppedURL(from: sender.draggingPasteboard) != nil ? .copy : []
    }

    func draggingUpdated(_ sender: NSDraggingInfo) -> NSDragOperation {
        return Self.extractDroppedURL(from: sender.draggingPasteboard) != nil ? .copy : []
    }

    func performDragOperation(_ sender: NSDraggingInfo) -> Bool {
        guard let url = Self.extractDroppedURL(from: sender.draggingPasteboard) else { return false }
        let openInNewTab = NSEvent.modifierFlags.contains(.command)
        onDropURL?(url, openInNewTab)
        return true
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
}

/// Optional Desktop 2 placement helper (`SAFARIUM_DESKTOP=2`) using SkyLight private APIs when explicitly requested.
enum DesktopSpacePlacer {
    typealias MainConnectionIDFunc = @convention(c) () -> Int32
    typealias CopyManagedDisplaySpacesFunc = @convention(c) (Int32) -> CFArray?
    typealias MoveWindowsToManagedSpaceFunc = @convention(c) (Int32, CFArray, UInt64) -> Void

    static func moveWindowToDesktopIfRequested(_ window: NSWindow) {
        guard let targetStr = ProcessInfo.processInfo.environment["SAFARIUM_DESKTOP"],
              let targetIndex = Int(targetStr),
              targetIndex >= 2 else {
            return
        }
        guard let handle = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY) else {
            return
        }
        defer { dlclose(handle) }

        guard let pMainConn = dlsym(handle, "CGSMainConnectionID"),
              let pCopySpaces = dlsym(handle, "CGSCopyManagedDisplaySpaces"),
              let pMoveWindows = dlsym(handle, "CGSMoveWindowsToManagedSpace") else {
            return
        }

        let mainConn = unsafeBitCast(pMainConn, to: MainConnectionIDFunc.self)()
        let copySpaces = unsafeBitCast(pCopySpaces, to: CopyManagedDisplaySpacesFunc.self)
        let moveWindows = unsafeBitCast(pMoveWindows, to: MoveWindowsToManagedSpaceFunc.self)

        guard let displays = copySpaces(mainConn) as? [[String: Any]] else { return }
        for display in displays {
            if let spaces = display["Spaces"] as? [[String: Any]], spaces.count >= targetIndex {
                let targetSpace = spaces[targetIndex - 1]
                if let spaceID = (targetSpace["id64"] as? NSNumber)?.uint64Value
                    ?? (targetSpace["ManagedSpaceID"] as? NSNumber)?.uint64Value {
                    let windowIDs = [NSNumber(value: window.windowNumber)] as CFArray
                    moveWindows(mainConn, windowIDs, spaceID)
                    return
                }
            }
        }
    }
}

/// Main macOS 27.3 Safari window controller calibrated 1:1 to `Reference/VisualDiffAudit.md`:
/// - Real unified `NSToolbar` (`52 pt`, Tahoe glossy 3D traffic lights, `window.isOpaque = true`, zero corner artifacts)
/// - Crisp `0.5 pt` horizontal bottom hairline at `y = 52.0 pt` (`#EAEAEA` light / `white 0.08` dark)
/// - `38 pt` concentric Liquid Glass capsules (`19 pt` radius + `7 pt` top inset = `26 pt` concentric) with `16–17 pt` SF Symbols
/// - Separate `sidebarCluster` & `backForwardCluster` so toggling sidebar NEVER merges glass into a blob
/// - `36 pt` unified address bar / equal-width continuous multi-tab track with subtle refined dark mode
/// - `240 pt` vibrant system-appearance split sidebar with `0.5 pt` vertical separator and `32 pt` rows
final class SafariWindowController: NSWindowController, NSWindowDelegate, NSToolbarDelegate, BrowserTabEngineDelegate {
    private let engine: BrowserEngine
    let isPrivate: Bool
    var onOpenPrivacyReport: (() -> Void)?
    var onSessionStateDidChange: (() -> Void)?
    private var lastEligibleWindowFrame: NSRect?
    private var tabs: [BrowserTabEngine] = []
    private var activeTabIndex: Int = 0
    private var preTearOffActiveTabID: String?
    private var tornOffTabID: String?
    private var closedTabURLs: [URL] = []
    /// Parallel stack matching `closedTabURLs` so reopened tabs restore at their exact original index & pinned state.
    private var closedTabMeta: [(index: Int, wasPinned: Bool, title: String)] = []
    /// When this window last closed a tab (the History menu reopens whichever of tab / window closed last).
    private(set) var lastTabClosedAt: CFAbsoluteTime = 0
    private var didOpenInitialTabs = false
    private var pendingMockColorSampleWorkItem: DispatchWorkItem?
    /// Tabs whose cached top-edge sample was taken while they were on screen. A sample taken while hidden (a tab
    /// restored or loaded in the background) is the pre-paint canvas, usually white, and a switch to that tab
    /// painted the toolbar with it for 0.5 s or more; such tabs get a fresh sample once they are shown.
    private var onScreenSampledTabIDs: Set<String> = []

    private let chromeController = AdaptiveChromeController()

    // Root split layout: [sidebarView (fixed 240pt, slides -240..0)] | [mainPaneView]
    private let rootView = NSView()
    private let sidebarView = SafariSidebarView()
    private var mainPaneLeadingConstraint: NSLayoutConstraint?
    private var isSidebarOpen = false
    private var sidebarProgress: CGFloat = 0.0
    private var sidebarAnimStartProgress: CGFloat = 0.0
    private var sidebarAnimTargetProgress: CGFloat = 0.0
    private var sidebarAnimStartTime: CFTimeInterval = 0.0
    private var sidebarDisplayLink: CADisplayLink?
    private var sidebarAnimating: Bool = false

    private let mainPaneView = NSView()
    private let contentStageView = NSView()
    private let extensionBackdropFill = NSView()
    private let pullToRefreshView = PullToRefreshView()
    private let nativePullToRefreshController = NativePullToRefreshController()
    private let webViewportScrollerView = WebViewportScrollerView()
    private var webViewportScrollerTopConstraint: NSLayoutConstraint?
    private let elasticScrollEngine = ElasticScrollEngine()
    private var isTrackpadScrollActive: Bool = false
    private var scrollIdleWorkItem: DispatchWorkItem?
    private var lastAppliedToolbarHDRDisabled: Bool?
    private let webContentHost = WebContentHostView()
    private let nativeVideoOverlay = NativeVideoOverlayContainerView()
    private var webContentTopConstraint: NSLayoutConstraint?
    private let startPageView = StartPageView()
    private var startPageTrailingConstraint: NSLayoutConstraint?
    private var separateTabStripTrailingConstraint: NSLayoutConstraint?
    private var favoritesBarTrailingConstraint: NSLayoutConstraint?
    private var findBarTrailingConstraint: NSLayoutConstraint?
    private let historyPageView = HistoryPageView()
    private let inspectPageView = InspectPageView()
    private let pageLoadErrorView = PageLoadErrorView()
    private let pageProblemBanner = PageProblemBannerView()
    private var pageProblemBannerHeight: NSLayoutConstraint?
    /// Tabs whose renderer died while in the background: loaded again when shown (Safari behaviour).
    private var renderProcessGoneTabIDs: [String: RenderProcessTerminationReason] = [:]
    /// When a crashed tab was last auto-reloaded; a second crash shortly after shows the error page.
    private var lastCrashRecoveryAt: [String: CFTimeInterval] = [:]
    /// Hung renderers the user chose to reload: their kill is not reported as a crash.
    private var userTerminatedRendererTabIDs: Set<String> = []
    private var tabLoadErrors: [String: BrowserPageLoadError] = [:]
    private var reloadingErrorTabIDs: Set<String> = []
    private let swipeNavigationController = SwipeNavigationController()
    let navigationTransitionCoordinator = NavigationTransitionCoordinator()
    private var tabLastBackgroundedAt: [String: CFTimeInterval] = [:]
    /// Recently visited background web tabs whose Chromium GPU surfaces stay resident in memory behind
    /// `webContentHost`'s opaque divider view (oldest at index 0, most recently used at the end).
    private var warmBackgroundTabIDs: [String] = []
    private let maxWarmBackgroundTabs: Int = {
        if let raw = ProcessInfo.processInfo.environment["SAFARIUM_MAX_WARM_TABS"],
           let parsed = Int(raw), parsed >= 0 {
            return parsed
        }
        return 12
    }()
    private var memoryPressureSource: DispatchSourceMemoryPressure?
    /// Tabs evicted from the warm pool whose Chromium view is hidden once standby capture completes.
    private var deferredHiddenTabIDs: Set<String> = []
    /// The tab being switched away from while `selectTab` runs. It stays on screen until the incoming tab presents,
    /// so chrome-row layout changes (Notify Me bar) must not re-inset it: that moved the old page for 2 frames.
    private var tabSwitchOutgoingTabID: String?
    private var standbyCaptureInFlightTabIDs: Set<String> = []
    private var deferredHideReadyToFlush: Bool = false
    private var deferredTabHideGeneration: Int = 0
    private var deferredRevealWebToolbarSyncTabID: String?
    private let tabOverviewView = TabOverviewView()
    private var tabOverviewTopConstraint: NSLayoutConstraint?
    private var isOverviewToolbarActive: Bool = false
    private var pendingOverviewDestinationTabID: String?
    private var pendingActiveCardFrameRefresh = false
    private var lastDeliveredFaviconKey: [String: String] = [:]
    private var pendingOverviewOpenToken: Int = 0
    private let tabHoverPreviewController = TabHoverPreviewController()
    private let addressBarPopover = AddressBarPopoverController()
    private var cachedPopoverHistoryDomainKey: (count: Int, firstURL: String, firstDate: TimeInterval, lastURL: String)?
    private var cachedPopoverHistoryByDomain: [String: (visitCount: Int, lastVisited: Date, title: String, url: URL)] = [:]
    private var cachedPopoverRecentHistoryOrder: [(domain: String, key: String, url: URL, title: String, visitedAt: Date, visitCount: Int)] = []
    private let pageMenuPopover = PageMenuPopoverController()
    private var isDistractionControlActive: Bool = false
    private var visuallyReadyTabIDs: Set<String> = []
    private var distractionSessionTabID: String?
    private var distractionSessionHost: String = ""
    private var distractionSessionSelectors: [String] = []
    private let distractionDustOverlayView = DistractionDustOverlayView()
    private let websiteSettingsPopover = WebsiteSettingsPopoverController()
    private let privacyPopover = PrivacyPopoverController()
    private var cachedPrivacySummary: PrivacyReportSummary = .empty
    private var privacySummaryWorkItem: DispatchWorkItem?
    private var lastPrivacySummaryRefreshTime: CFTimeInterval = 0
    private let findBarView = PageFindBarView()
    private var findBarHeightConstraint: NSLayoutConstraint?
    private var isFindBarVisible: Bool = false
    private var toolbarCustomizationStore: ToolbarCustomizationStore {
        ToolbarCustomizationStore.shared(isPrivate: isPrivate)
    }
    private lazy var customizeToolbarSheet = CustomizeToolbarSheetView(toolbarStore: toolbarCustomizationStore)
    private let downloadController = DownloadAnimationController()
    // CEF delivers progress through the initiating browser even after its blank
    // tab leaves the strip. Keep it alive through pause/resume until termination.
    private var downloadHosts: [UInt32: BrowserTabEngine] = [:]

    private let toolbarFrostView = ToolbarGlassView()
    private var toolbarFrostHeightConstraint: NSLayoutConstraint?
    private var toolbarFrostBottomConstraint: NSLayoutConstraint?
    private let toolbarBarView = NSView()
    private let separateTabStripView = SeparateTabStripView()
    private var separateTabStripHeightConstraint: NSLayoutConstraint?
    private var separateStripAnimToken: Int = 0
    private var verticalRailAnimToken: Int = 0
    private var findBarAnimToken: Int = 0
    private let favoritesBarView = FavoritesBarView()
    private var favoritesBarHeightConstraint: NSLayoutConstraint?
    private let describedExtensionBanner = NSView()
    private var describedExtensionBannerHeight: NSLayoutConstraint?
    private var pendingDescribedExtension: (draft: DescribedExtensionDraft, installedID: String?)?
    private var describedExtensionInstallInProgress = false
    private var describedExtensionInstallError: String?
    private var describedExtensionSheet: NSWindow?
    private let notifyMeBanner = NSView()
    private var notifyMeBannerHost: NSHostingView<NotifyMeBanner>?
    private var notifyMeBannerHeight: NSLayoutConstraint?
    private var notifyMeBannerURL: URL?
    private var isNotifyMeBannerDismissed = false
    private var displayedNotifyMeTask: NotifyMeTask?
    private var notifyMeModal: NSWindow?
    private var notifyMePage: (tabID: String, url: URL)?

    private var chromeRowsAboveFindBar: CGFloat {
        (separateTabStripHeightConstraint?.constant ?? 0)
            + (favoritesBarHeightConstraint?.constant ?? 0)
            + (describedExtensionBannerHeight?.constant ?? 0)
    }

    /// Height of the chrome rows the toolbar glass covers (everything below the toolbar except the Notify Me bar).
    private var glassChromeRowsHeight: CGFloat {
        chromeRowsAboveFindBar + (findBarHeightConstraint?.constant ?? 0)
    }

    /// The Notify Me bar and Page Problem banner: rows under the toolbar glass rather than inside it
    /// (the glass ends above them), still pushing the page down.
    private var notifyMeRowHeight: CGFloat { notifyMeBannerHeight?.constant ?? 0 }
    private var pageProblemRowHeight: CGFloat { pageProblemBannerHeight?.constant ?? 0 }

    /// Height of the rows below the toolbar.
    private var extraChromeRowsHeight: CGFloat {
        glassChromeRowsHeight + notifyMeRowHeight + pageProblemRowHeight
    }
    private let verticalTabRailView = VerticalTabRailView()
    private var verticalTabRailWidthConstraint: NSLayoutConstraint?
    private let toolbarSDRClampOverlay = ToolbarSDRClampOverlayView()
    private let verticalRailSDRClampOverlay = ToolbarSDRClampOverlayView()
    private let toolbarBottomHairline = NSView()
    private let privateLockOverlay = PrivateWindowLockOverlayView()
    private var isPrivateWindowLocked: Bool = false
    private var privateResignTime: Date?
    private var privateAutoLockTimer: Timer?
    private var privateLockObservers: [(center: NotificationCenter, token: NSObjectProtocol)] = []
    /// Auxiliary windows (popovers, sheets, devtools, sign-in popups) made invisible while locked, with their prior state.
    private var privateLockHiddenWindows: [(window: NSWindow, alpha: CGFloat, ignoresMouse: Bool)] = []
    private weak var privateLockSavedResponder: NSResponder?
    private var privateLockTransitionToken: Int = 0
    /// True while this Private window's content is hidden behind the lock overlay.
    var isPrivacyLocked: Bool { isPrivateWindowLocked }
    private var allowedHTTPHosts: Set<String> = []
    private var tabLastActiveAt: [String: Date] = [:]
    private var pinnedTabIDs: Set<String> = []
    private(set) var selectedTabIDs: Set<String> = []
    private var selectionAnchorTabID: String? = nil
    var contextMenuTabID: String? = nil
    private var autoCloseTimer: Timer?

    // Gesture & input monitors (ported verbatim from Safarium's native AppKit state machine)
    private var magnifyMonitor: Any?
    private var scrollWheelMonitor: Any?
    private var mouseDownMonitor: Any?
    private var rightClickMonitor: Any?
    private var middleClickMonitor: Any?
    private var keyDownMonitor: Any?
    private var engineNewTabObserver: NSObjectProtocol?
    private var spaceScrollObserver: NSObjectProtocol?
    /// Where the Space glide's synthetic wheel events land, as fractions of the web view (top-left origin). The page
    /// picks a point over its real scroller: the view centre can sit on a fixed overlay above an inner scroller, and
    /// wheel events there scrolled nothing ("Space blocked until I move the cursor"). nil = centre.
    private var spaceGlideTargetFraction: CGPoint?
    private var settingsObserver: NSObjectProtocol?
    private var extensionsObserver: NSObjectProtocol?
    private var websitePolicyObserver: NSObjectProtocol?
    private var toolbarCustomizationObserver: NSObjectProtocol?
    private var autoOpenedDownloadIDs: Set<UInt32> = []
    private var middleClickPressedTabID: String?
    private var lastMouseDownInWindow: NSPoint?
    private var lastScrollSyncedTabID: String?
    private var lastScrollProbeAt: CFTimeInterval = 0
    private var lastScrollProbePoint: NSPoint = .zero
    /// Tracks the last unvisited tab opened next to the current tab so consecutive new tabs chain in order.
    private var unvisitedChildTabChainEndID: String?
    /// Maps a link-opened tab's ID to the tab that opened it so closing the child returns to its opener.
    private var tabOpenerID: [String: String] = [:]
    /// Tracks tabs opened from a link so a swipe-back gesture at the start of their history can close them.
    private var linkOpenedTabIDs: Set<String> = []

    private let pinchCoordinator = PinchGestureCoordinator()
    private var pinchMetricsLink: CADisplayLink?
    private var pinchMetricsPending = false

    // Only the shell's scrollbar follows this clock. Input and page scale go
    // directly to Chromium, including when the renderer skips a frame.
    @objc private func flushPinchMetrics(_ link: CADisplayLink) {
        guard pinchMetricsPending, let tab = activeTab else { return }
        pinchMetricsPending = false
        syncElasticMetrics(for: tab, isFreshTelemetry: false)
    }

    private func stopPinchMetrics() {
        pinchMetricsLink?.invalidate()
        pinchMetricsLink = nil
        pinchMetricsPending = false
    }
    private var overviewOpenTarget: Bool {
        get { pinchCoordinator.overviewOpenTarget }
        set { pinchCoordinator.overviewOpenTarget = newValue }
    }
    private var cachedStartPageSnapshot: NSImage?
    private var cachedStartPageSnapshotSize: NSSize = .zero
    private var isHTMLFullscreenActive: Bool = false
    private var htmlFullscreenTabID: String?
    private var enteredMacFullScreenForHTMLVideo: Bool = false
    private var savedSidebarOpenBeforeHTMLFullscreen: Bool = false
    private var savedWindowedFrameBeforeHTMLFullscreen: NSRect?
    private var proposedFullScreenContentSize: NSSize?
    private var savedWindowBackgroundColorBeforeHTMLFullscreen: NSColor?
    private var savedExtensionBackdropCGColorBeforeHTMLFullscreen: CGColor?
    private var isFullScreenTransitionInFlight: Bool = false
    private var isHTMLFullscreenLayerAnimating: Bool = false
    private var htmlFullscreenResizeCountDuringTransition: Int = 0
    private var htmlFullscreenTransitionBackdropLayer: CALayer?
    private var htmlFullscreenExitTargetFrame: NSRect?
    private var pendingExitMacFullScreenAfterEnter: Bool = false
    private var pendingEnterMacFullScreenAfterExit: Bool = false
    private var useCustomHTMLFullscreenAnimation: Bool = false
    private var restoreChromeAfterExitZoom = false
    private var htmlFullscreenOverlayLayer: CALayer?
    private var htmlFullscreenSwapTimer: Timer?
    private var htmlFullscreenPendingExitShrink: (() -> Void)?
    private var htmlFullscreenChromeRestorePending: Bool = false
    private var htmlFullscreenAnimationToken: UInt64 = 0
    private var htmlFullscreenLayerAnimToken: UInt64 = 0
    private var htmlVideoFullscreenController: HTMLVideoFullscreenWindowController?
    private let htmlFullscreenTabOverlay = HTMLVideoFullscreenTabOverlayView()
    private let inWindowVideoZoom = FullscreenVideoZoom()
    private var htmlFullscreenBrowserPlaceholderLayer: CALayer?
    private var htmlFullscreenPlaceholderTimer: Timer?
    /// Tabs whose cached fullscreen source rect is a video picture rect (see `fillsSourceRect`).
    private var htmlFullscreenSourceFillTabIDs = Set<String>()
    /// True intrinsic video aspect ratio (`videoWidth / videoHeight`) reported right before fullscreen enter.
    private var htmlFullscreenVideoAspectByTabID: [String: (aspect: CGFloat, updatedAt: CFTimeInterval)] = [:]
    /// Latest video still captured for enter/exit fullscreen (native HDR capture preferred; SDR canvas fallback).
    private var htmlFullscreenVideoStill: (tabID: String, image: CGImage, isHDR: Bool, at: CFTimeInterval)?
    private var htmlFullscreenVideoStillLayer: CALayer?
    private var htmlFullscreenPlaceholderTabID: String?
    /// The fullscreen window's anchored exit still covers the video rect: the placeholder shows a black player.
    private var htmlFullscreenPlaceholderStillBlanked = false
    private var htmlFullscreenPaintedSignalAt: CFTimeInterval?
    /// Dedicated video fullscreen was requested and waits briefly for the page's rect + still.
    private var htmlFullscreenLaunchPending = false
    private var htmlFullscreenSurfaceFallbackInFlight = false
    private var htmlFullscreenHDRCaptureInFlight = false
    private var htmlFullscreenHDRCaptureToken: UInt64 = 0
    private var htmlFullscreenPendingTaintedEnterTabID: String?
    private var htmlFullscreenTaintedEnterHasStandby = false
    /// Page copy taken at the enter gate when the tab's standby copy was stale (scrolled since): the placeholder's
    /// picture of the page for the whole fullscreen session.
    private var htmlFullscreenPreEnterSurface: (tabID: String, surface: IOSurface, at: CFTimeInterval)?
    private var htmlFullscreenSavedSourceLocalRect: NSRect?
    private var lastKnownNativeVideoRectByTabID: [String: (rect: NSRect, updatedAt: CFTimeInterval)] = [:]

    private var recentSites: [StartPageView.RecentEntry] = [
        .init(title: "Apple", domain: "apple.com", url: URL(string: "https://www.apple.com/")!, favicon: nil),
        .init(title: "GitHub", domain: "github.com", url: URL(string: "https://github.com/")!, favicon: nil)
    ]

    // All toolbar capsules strictly equalized to 36 pt height (y = 8..44), matching the 36 pt tab track 1:1
    private var effectiveSidebarCapsuleWidth: CGFloat {
        let sidebarEnabled = toolbarCustomizationStore.isVisibleInToolbar(.sidebar)
        if !sidebarEnabled && !sidebarCapsule.hasMergedExtensions && !sidebarCapsule.hasPlaceholder {
            return 0.0
        }
        let base: CGFloat = sidebarEnabled ? (isPrivate ? 104.0 : SafariMetrics.sidebarCapsuleWidth) : 0.0
        return max(base, sidebarCapsule.currentRequiredWidth)
    }

    private let sidebarCluster = GlassToolbarClusterView(spacing: 0, mergeSpacing: 0)
    private lazy var sidebarCapsule: GlassActionCapsule = {
        if isPrivate {
            return GlassActionCapsule(specs: [
                .init(id: "sidebar", symbolName: "sidebar.left", tooltip: "Show or Hide Sidebar (⌘⇧L)", width: 34, pointSize: 16.8, weight: .medium, fullContrastInk: true, onClick: { [weak self] in self?.toggleSidebar() }),
                .init(id: "privateLabel", title: "Private", tooltip: "Private Browsing", width: 58, pointSize: 13.5, weight: .semibold, onClick: { [weak self] in self?.toggleSidebar() })
            ], horizontalPadding: 6)
        }
        return GlassActionCapsule(specs: [
            .init(
                id: "sidebar",
                symbolName: "sidebar.left",
                tooltip: "Show or Hide Sidebar (⌘⇧L)",
                width: 35,
                pointSize: 16.8,
                weight: .medium,
                imageOffsetX: 1.0,
                fullContrastInk: true,
                hoverPillSize: NSSize(width: 34.0, height: 33.0),
                hoverPillOffsetX: 1.0,
                onClick: { [weak self] in self?.toggleSidebar() }
            ),
            .init(
                id: "tabGroups",
                symbolName: "chevron.down",
                tooltip: "Tab Groups",
                width: 29,
                pointSize: 10.5,
                weight: .semibold,
                imageOffsetX: -4.0,
                hoverPillSize: NSSize(width: 34.0, height: 33.0),
                hoverPillOffsetX: -4.0,
                onClick: { [weak self] in self?.showTabGroupsMenu() }
            )
        ], horizontalPadding: 0)
    }()

    private let backForwardCluster = GlassToolbarClusterView(spacing: 0, mergeSpacing: 0)
    private var backForwardWidthConstraint: NSLayoutConstraint?
    private var lastAnimatedBackForwardState: (canBack: Bool, canForward: Bool)?
    /// End time of the running toolbar chain animation (back/forward pop in/out); refreshes before it leave it alone.
    private var toolbarChainAnimatingUntil: CFTimeInterval = 0
    private var backForwardAnimToken: Int = 0
    private var pendingBackForwardCollapseWidth: CGFloat?
    private var lastPublishedForegroundTabKey: String?
    private lazy var backForwardCapsule: GlassActionCapsule = GlassActionCapsule(specs: [
        .init(
            id: "back",
            symbolName: "chevron.backward",
            tooltip: "Back (⌘[)",
            width: 36,
            pointSize: 15.5,
            weight: .regular,
            onClick: { [weak self] in self?.navigateBackInActiveTab() },
            longPressMenuProvider: { [weak self] in self?.buildBackForwardHistoryMenu(direction: .back) }
        ),
        .init(
            id: "forward",
            symbolName: "chevron.forward",
            tooltip: "Forward (⌘])",
            width: 36,
            pointSize: 15.5,
            weight: .regular,
            onClick: { [weak self] in self?.navigateForwardInActiveTab() },
            longPressMenuProvider: { [weak self] in self?.buildBackForwardHistoryMenu(direction: .forward) }
        )
    ], horizontalPadding: 0, fullSlotHover: true, showsSegmentDivider: true)

    private lazy var extensionsCoordinator = ExtensionsToolbarCoordinator(isPrivate: isPrivate)
    private let extensionPopoverController = ExtensionPopoverController()
    // Toolbar chain (see `rebuildToolbarChain`): clusters can sit on either side of the address bar.
    private let sidebarSlotGuide = NSLayoutGuide()
    private var sidebarSlotWidthConstraint: NSLayoutConstraint?
    private var toolbarChainConstraints: [NSLayoutConstraint] = []
    private var chainLeftOriginConstraint: NSLayoutConstraint?
    private var chainLeftGapConstraints: [NSLayoutConstraint] = []
    private var chainRightGapConstraints: [NSLayoutConstraint] = []
    private var chainRightEdgeConstraint: NSLayoutConstraint?
    private var chainLeftNodes: [ToolbarChainNode] = []
    private var chainRightNodes: [ToolbarChainNode] = []
    private var chainSignature = ""
    private var chainWidths: [ObjectIdentifier: CGFloat] = [:]
    /// True only while the sidebar pane is fully open (toolbar chain starts at the pane edge, sidebar toggle hidden).
    private var toolbarChainSidebarOpen = false
    private var afterSidebarExtWidthConstraint: NSLayoutConstraint?
    private var privacyShieldWidthConstraint: NSLayoutConstraint?
    private var leftCustomActionWidthConstraint: NSLayoutConstraint?
    private var leftExtWidthConstraint: NSLayoutConstraint?
    private var tabAddressBarLeadingConstraint: NSLayoutConstraint?
    private var tabAddressBarTrailingConstraint: NSLayoutConstraint?
    private var rightExtWidthConstraint: NSLayoutConstraint?
    private var trailingExtWidthConstraint: NSLayoutConstraint?

    private let privacyShieldCluster = GlassToolbarClusterView(spacing: 0, mergeSpacing: 0)
    private lazy var privacyShieldCapsule: GlassActionCapsule = GlassActionCapsule(specs: [
        .init(id: "privacyShield", symbolName: "shield.lefthalf.filled", tooltip: "Privacy Report", width: 30, pointSize: 15.0, weight: .regular, onClick: { [weak self] in
            self?.showPrivacyPopover()
        })
    ], horizontalPadding: 3)

    private let leftCustomActionCluster = GlassToolbarClusterView(spacing: 0, mergeSpacing: 0)
    private lazy var leftCustomActionCapsule: GlassActionCapsule = GlassActionCapsule(
        specs: makeMovableActionSpecs(),
        horizontalPadding: 3
    )

    private let tabAddressBar = CompactTabAddressBar()

    private let rightGlassContainer = GlassToolbarClusterView(spacing: 0, mergeSpacing: 0)
    private lazy var rightActionCapsule: GlassActionCapsule = GlassActionCapsule(
        specs: makeMovableActionSpecs(),
        horizontalPadding: 3
    )

    private struct NativeToolbarDragSession {
        let itemID: CustomizableToolbarItemID
        let originSide: ToolbarActionSide?
        let sourceCapsule: GlassActionCapsule?
        let sourceButtonID: String?
        let startWindowPoint: NSPoint
        var hasStartedDragging: Bool
        var ghostView: NSView?
    }
    private var nativeToolbarDrag: NativeToolbarDragSession?

    private func makeMovableActionSpecs() -> [GlassActionCapsule.ActionSpec] {
        [
            .init(id: "startPage", symbolName: "square.grid.2x2", tooltip: "Show Start Page", width: 34, pointSize: 15.0, weight: .regular, onClick: { [weak self] in
                self?.navigateActiveTab(to: URL(string: "safarium://start")!)
            }),
            .init(id: "home", symbolName: "house", tooltip: "Home (⌘⇧H)", width: 34, pointSize: 15.0, weight: .regular, onClick: { [weak self] in
                self?.goToHomepage()
            }),
            .init(id: "history", symbolName: "clock.arrow.circlepath", tooltip: "History", width: 34, pointSize: 15.0, weight: .regular, onClick: { [weak self] in
                guard let self else { return }
                if !self.isSidebarOpen { self.toggleSidebar() }
            }),
            .init(id: "bookmarks", symbolName: "book", tooltip: "Add to Favorites (⌘D)", width: 34, pointSize: 15.0, weight: .regular, onClick: { [weak self] in
                self?.bookmarkCurrentPage()
            }),
            .init(id: "zoom", symbolName: "textformat.size", tooltip: "Zoom In / Reset", width: 34, pointSize: 15.0, weight: .regular, onClick: { [weak self] in
                guard let self, let tab = self.activeTab, !tab.isStartPage else { return }
                if abs(tab.pageZoomFactor - 1.0) > 0.05 {
                    self.resetZoomActiveTab()
                } else {
                    self.zoomInActiveTab()
                }
            }),
            .init(id: "reload", symbolName: "arrow.clockwise", tooltip: "Reload Page (⌘R)", width: 34, pointSize: 15.0, weight: .regular, onClick: { [weak self] in
                self?.reloadActiveTab()
            }),
            .init(id: "settings", symbolName: "gearshape", tooltip: "Settings (⌘,)", width: 34, pointSize: 15.0, weight: .regular, onClick: {
                (NSApp.delegate as? AppDelegate)?.showSettingsWindow(pane: .general)
            }),
            .init(id: "print", symbolName: "printer", tooltip: "Print (⌘P)", width: 34, pointSize: 15.0, weight: .regular, onClick: { [weak self] in
                guard let win = self?.window else { return }
                win.printWindow(nil)
            }),
            .init(id: "webInspector", symbolName: "ladybug", tooltip: "Show Web Inspector (⌥⌘I)", width: 34, pointSize: 15.0, weight: .regular, onClick: { [weak self] in
                self?.showDevToolsForActiveTab()
            }),
            .init(id: "privacyReport", symbolName: "shield.lefthalf.filled", tooltip: "Privacy Report", width: 34, pointSize: 15.0, weight: .regular, onClick: { [weak self] in
                self?.showPrivacyPopover()
            }),
            .init(id: "downloads", symbolName: "arrow.down.circle", tooltip: "Show Downloads", width: 36, pointSize: 16.0, weight: .regular, onClick: { [weak self] in self?.showDownloadsPopover() }),
            .init(id: "share", symbolName: "square.and.arrow.up", tooltip: "Share", width: 35, pointSize: 15.5, weight: .regular, onClick: { [weak self] in self?.showShareMenu() }),
            .init(id: "newTab", symbolName: "plus", tooltip: "New Tab (⌘T)", width: 35, pointSize: 16.5, weight: .regular, onClick: { [weak self] in
                guard let self else { return }
                let target = BrowserSettings.shared.resolvedNewTabURL(activeTabURL: self.activeTab?.currentURL)
                self.createNewTab(url: target, activate: true)
            }),
            .init(id: "tabOverview", symbolName: "square.on.square", tooltip: "Show Tab Overview (⇧⌘\\)", width: 36, pointSize: 15.5, weight: .regular, onClick: { [weak self] in self?.toggleTabOverview() })
        ]
    }

    private var activeTab: BrowserTabEngine? {
        guard activeTabIndex >= 0 && activeTabIndex < tabs.count else { return nil }
        return tabs[activeTabIndex]
    }

    var activeWebPageURLString: String? {
        guard let url = activeTab?.currentURL,
              url.isWebURL else { return nil }
        return url.absoluteString
    }

    var canSaveActiveTab: Bool {
        guard let tab = activeTab else { return false }
        return !tab.isNativeInternalPage && tabLoadErrors[tab.tabID] == nil
    }

    func dismissExtensionPopover(restoreParentKey: Bool = true) {
        extensionPopoverController.close(restoreParentKey: restoreParentKey)
    }

    private func visibleExtensionsForWindow(_ extensions: [BrowserExtensionItem]) -> [BrowserExtensionItem] {
        isPrivate ? extensions.filter(\.allowInPrivate) : extensions
    }

    func openWebsitesSummary() -> [(host: String, favicon: NSImage?)] {
        var seen = Set<String>()
        var result: [(String, NSImage?)] = []
        for tab in tabs {
            guard let url = tab.currentURL,
                  url.isWebURL,
                  let host = url.host?.lowercased(), !host.isEmpty else { continue }
            let clean = host.hasPrefix("www.") ? String(host.dropFirst(4)) : host
            if seen.insert(clean).inserted {
                result.append((clean, tab.favicon))
            }
        }
        return result
    }

    init(engine: BrowserEngine, isPrivate: Bool = false, initialFrameOverride: NSRect? = nil) {
        self.engine = engine
        self.isPrivate = isPrivate

        let restoredFrame = initialFrameOverride.flatMap { BrowserSettings.shared.clampWindowFrame($0) }
            ?? BrowserSettings.shared.savedWindowFrame()
        let initialFrame: NSRect
        if let restoredFrame {
            initialFrame = restoredFrame
        } else {
            let screenFrame = NSScreen.main?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1512, height: 944)
            let winW = floor(min(SafariMetrics.defaultWindowWidth, screenFrame.width - 80))
            let winH = floor(min(SafariMetrics.defaultWindowHeight, screenFrame.height - 60))
            let origin = NSPoint(
                x: round(screenFrame.midX - winW / 2.0),
                y: round(screenFrame.midY - winH / 2.0)
            )
            initialFrame = NSRect(origin: origin, size: NSSize(width: winW, height: winH))
        }
        self.lastEligibleWindowFrame = initialFrame

        let window = SafariWindow(
            contentRect: initialFrame,
            styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        let appName = BrowserSettings.shared.effectiveAppDisplayName
        window.title = isPrivate ? "\(appName) — Private" : appName
        window.titleVisibility = .hidden
        window.titlebarAppearsTransparent = true
        window.titlebarSeparatorStyle = .none
        window.isMovableByWindowBackground = false
        window.acceptsMouseMovedEvents = true
        window.minSize = NSSize(width: SafariMetrics.minWindowWidth, height: SafariMetrics.minWindowHeight)
        window.contentMinSize = NSSize(width: SafariMetrics.minWindowWidth, height: SafariMetrics.minWindowHeight)
        window.collectionBehavior = [.fullScreenPrimary]
        window.backgroundColor = .white
        // Native opaque window prevents corner pixel clipping artifacts around the 26pt macOS 27 window curve!
        window.isOpaque = true
        // Disable macOS AppKit WindowTab state restoration to avoid CoreSpotlight/Biome XPC spam on ad-hoc builds.
        window.isRestorable = false
        window.registerForDraggedTypes([.URL, .fileURL, .string])

        super.init(window: window)
        // We manage window placement explicitly (restored/closed positions + manual cascade);
        // AppKit's default shouldCascadeWindows=true silently shifts frames inside showWindow(nil).
        shouldCascadeWindows = false
        window.delegate = self

        // Attach real unified NSToolbar so macOS 27 Tahoe natively renders glossy 3D 16pt traffic lights
        // at exact (18, 18), (41, 18), (64, 18) (23pt pitch) + exact 52pt unified titlebar height!
        let nativeToolbar = NSToolbar(identifier: "SafariumUnifiedToolbar")
        nativeToolbar.delegate = self
        nativeToolbar.displayMode = .iconOnly
        nativeToolbar.allowsUserCustomization = false
        window.toolbar = nativeToolbar
        window.toolbarStyle = .unified
        if let restoredFrame {
            window.setFrame(restoredFrame, display: false)
        }

        setupUI()
        if isPrivate {
            startPageView.configurePrivateMode(true)
            tabAddressBar.isPrivateMode = true
        }
        wireCallbacks()
        installEventMonitors()
        installMemoryPressureMonitor()
    }

    private func installMemoryPressureMonitor() {
        let source = DispatchSource.makeMemoryPressureSource(eventMask: [.warning, .critical], queue: .main)
        source.setEventHandler { [weak self, weak source] in
            guard let self, let source else { return }
            let event = source.data
            if event.contains(.critical) {
                self.trimWarmBackgroundTabsIfNeeded(limit: 0)
            } else if event.contains(.warning) {
                self.trimWarmBackgroundTabsIfNeeded(limit: min(3, self.maxWarmBackgroundTabs))
            }
        }
        source.resume()
        memoryPressureSource = source
    }

    func markInitialTabsHandled() {
        didOpenInitialTabs = true
    }

    deinit {
        memoryPressureSource?.cancel()
        memoryPressureSource = nil
        htmlVideoFullscreenController?.cancelImmediately()
        htmlVideoFullscreenController = nil
        autoCloseTimer?.invalidate()
        autoCloseTimer = nil
        privacySummaryWorkItem?.cancel()
        privacySummaryWorkItem = nil
        sidebarDisplayLink?.invalidate()
        sidebarDisplayLink = nil
        navigationTransitionCoordinator.cancelImmediately()
        elasticScrollEngine.invalidate()
        if let magnifyMonitor { NSEvent.removeMonitor(magnifyMonitor) }
        if let scrollWheelMonitor { NSEvent.removeMonitor(scrollWheelMonitor) }
        if let mouseDownMonitor { NSEvent.removeMonitor(mouseDownMonitor) }
        if let rightClickMonitor { NSEvent.removeMonitor(rightClickMonitor) }
        if let middleClickMonitor { NSEvent.removeMonitor(middleClickMonitor) }
        if let keyDownMonitor { NSEvent.removeMonitor(keyDownMonitor) }
        if let engineNewTabObserver { NotificationCenter.default.removeObserver(engineNewTabObserver) }
        if let spaceScrollObserver { NotificationCenter.default.removeObserver(spaceScrollObserver) }
        if let settingsObserver { NotificationCenter.default.removeObserver(settingsObserver) }
        if let extensionsObserver { NotificationCenter.default.removeObserver(extensionsObserver) }
        if let websitePolicyObserver { NotificationCenter.default.removeObserver(websitePolicyObserver) }
        if let toolbarCustomizationObserver { NotificationCenter.default.removeObserver(toolbarCustomizationObserver) }
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    // MARK: - NSToolbarDelegate (non-empty unified bar with .flexibleSpace so macOS 27 Tahoe activates native 52pt titlebar + glossy 3D 16pt traffic lights)

    // No items: the native toolbar only provides the unified titlebar (traffic lights, height). Even one flexible
    // space made AppKit's SwiftUI-backed toolbar view re-lay out on every resize step (~30% of a step's main thread).
    func toolbarAllowedItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] { [] }
    func toolbarDefaultItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] { [] }

    func openInitialTabsIfNeeded() {
        if !didOpenInitialTabs {
            didOpenInitialTabs = true
            window?.layoutIfNeeded()
            openInitialTabs()
        } else if let tab = activeTab {
            if tab.contentView.superview !== webContentHost {
                tab.attach(to: webContentHost)
            }
            tab.contentView.isHidden = false
            refreshToolbarUI()
        }
    }

    private func setupUI() {
        guard let window else { return }

        rootView.wantsLayer = true
        rootView.layer?.masksToBounds = true
        window.contentView = rootView

        // 1. Main content pane (spans full width during GPU sidebar slide; settles at leading = 0 or 240)
        mainPaneView.translatesAutoresizingMaskIntoConstraints = false
        mainPaneView.wantsLayer = true
        mainPaneView.layer?.masksToBounds = true
        rootView.addSubview(mainPaneView)

        let mplc = mainPaneView.leadingAnchor.constraint(equalTo: rootView.leadingAnchor, constant: 0)
        self.mainPaneLeadingConstraint = mplc

        // 2. Vibrant 240pt split Sidebar above mainPaneView so pure-GPU CATransform3D sliding requires
        //    ZERO Auto Layout solves and ZERO Chromium resizes across all 120Hz frames!
        sidebarView.isHidden = true
        sidebarView.wantsLayer = true
        sidebarView.layer?.masksToBounds = false
        rootView.addSubview(sidebarView)

        NSLayoutConstraint.activate([
            rootView.widthAnchor.constraint(greaterThanOrEqualToConstant: SafariMetrics.minWindowWidth),
            mplc,
            mainPaneView.trailingAnchor.constraint(equalTo: rootView.trailingAnchor),
            mainPaneView.topAnchor.constraint(equalTo: rootView.topAnchor),
            mainPaneView.bottomAnchor.constraint(equalTo: rootView.bottomAnchor),

            sidebarView.leadingAnchor.constraint(equalTo: rootView.leadingAnchor),
            sidebarView.widthAnchor.constraint(equalToConstant: SafariMetrics.sidebarDefaultWidth),
            sidebarView.topAnchor.constraint(equalTo: rootView.topAnchor),
            sidebarView.bottomAnchor.constraint(equalTo: rootView.bottomAnchor)
        ])

        // 2b. Narrow 44pt Vertical Tab Icon Rail (full-height on left edge so glass is seamless with top toolbar)
        verticalTabRailView.translatesAutoresizingMaskIntoConstraints = false
        verticalTabRailView.isHidden = true
        mainPaneView.addSubview(verticalTabRailView)
        let railW = verticalTabRailView.widthAnchor.constraint(equalToConstant: 0)
        self.verticalTabRailWidthConstraint = railW
        NSLayoutConstraint.activate([
            verticalTabRailView.leadingAnchor.constraint(equalTo: mainPaneView.leadingAnchor),
            verticalTabRailView.topAnchor.constraint(equalTo: mainPaneView.topAnchor),
            verticalTabRailView.bottomAnchor.constraint(equalTo: mainPaneView.bottomAnchor),
            railW
        ])

        // 3. Full-bleed content stage starting cleanly beside the vertical tab rail (zero webpage clipping)
        //    while extending behind the 52pt top toolbar for live 120Hz glass refraction.
        contentStageView.translatesAutoresizingMaskIntoConstraints = false
        contentStageView.wantsLayer = true
        contentStageView.layer?.masksToBounds = true
        mainPaneView.addSubview(contentStageView)
        NSLayoutConstraint.activate([
            contentStageView.leadingAnchor.constraint(equalTo: verticalTabRailView.trailingAnchor),
            contentStageView.trailingAnchor.constraint(equalTo: mainPaneView.trailingAnchor),
            contentStageView.topAnchor.constraint(equalTo: mainPaneView.topAnchor),
            contentStageView.bottomAnchor.constraint(equalTo: mainPaneView.bottomAnchor)
        ])

        extensionBackdropFill.translatesAutoresizingMaskIntoConstraints = false
        extensionBackdropFill.wantsLayer = true
        extensionBackdropFill.layer?.backgroundColor = NSColor.white.cgColor
        contentStageView.addSubview(extensionBackdropFill)
        NSLayoutConstraint.activate([
            extensionBackdropFill.leadingAnchor.constraint(equalTo: contentStageView.leadingAnchor),
            extensionBackdropFill.trailingAnchor.constraint(equalTo: contentStageView.trailingAnchor),
            extensionBackdropFill.topAnchor.constraint(equalTo: contentStageView.topAnchor),
            extensionBackdropFill.bottomAnchor.constraint(equalTo: contentStageView.bottomAnchor)
        ])

        // 4a. Web content host. It runs behind the translucent toolbar, like Safari: the page carries a matching top
        //     inset (BrowserCore `installUnderToolbarInset`, fed by `syncPageTopInset`), so nothing is hidden at the
        //     top and scrolled content slides under the glass.
        webContentHost.translatesAutoresizingMaskIntoConstraints = false
        webContentHost.wantsLayer = true
        webContentHost.allowedTouchTypes = [.indirect]
        contentStageView.addSubview(webContentHost)

        let wtc = webContentHost.topAnchor.constraint(equalTo: contentStageView.topAnchor, constant: 0)
        self.webContentTopConstraint = wtc
        NSLayoutConstraint.activate([
            webContentHost.leadingAnchor.constraint(equalTo: contentStageView.leadingAnchor),
            webContentHost.trailingAnchor.constraint(equalTo: contentStageView.trailingAnchor),
            wtc,
            webContentHost.bottomAnchor.constraint(equalTo: contentStageView.bottomAnchor)
        ])

        // 4a-2. Video controls are embedded directly inside the webpage DOM (static position; no AppKit overlay).

        // 4b. Transparent 120Hz pull-to-refresh spinner overlay pinned directly below the 52pt toolbar
        //     so it sits cleanly in the rubber-band reveal gap (y = 52..52+offset).
        contentStageView.addSubview(pullToRefreshView)
        NSLayoutConstraint.activate([
            pullToRefreshView.leadingAnchor.constraint(equalTo: contentStageView.leadingAnchor),
            pullToRefreshView.trailingAnchor.constraint(equalTo: contentStageView.trailingAnchor),
            pullToRefreshView.topAnchor.constraint(equalTo: contentStageView.topAnchor),
            pullToRefreshView.bottomAnchor.constraint(equalTo: contentStageView.bottomAnchor)
        ])

        elasticScrollEngine.attach(targetView: webContentHost, spinnerView: pullToRefreshView)
        nativePullToRefreshController.attach(targetView: webContentHost, stageView: contentStageView, spinnerView: pullToRefreshView)
        nativePullToRefreshController.onTriggerRefresh = { [weak self] in
            self?.reloadActiveTab()
        }
        nativePullToRefreshController.onOverscrollChanged = { [weak self] overscrollY in
            self?.webViewportScrollerView.updateOverscrollY(overscrollY)
        }
        nativePullToRefreshController.onInteractionChanged = { [weak self] active in
            guard let self else { return }
            if !active && !self.isTrackpadScrollActive && !self.elasticScrollEngine.isElasticInteractionActive && !self.pinchCoordinator.isActive {
                self.activeTab?.setScrollInteractionActive(false)
            }
        }

        // 4b-2. Native macOS overlay scrollbar pinned strictly below the toolbar stack (`y = toolbarStackHeight..bottom`)
        //       so the root page scrollbar never extends behind the toolbar when at the top (`scrollY == 0`).
        contentStageView.addSubview(webViewportScrollerView)
        let scrollerTop = webViewportScrollerView.topAnchor.constraint(equalTo: contentStageView.topAnchor, constant: webPageTopInset)
        self.webViewportScrollerTopConstraint = scrollerTop
        NSLayoutConstraint.activate([
            webViewportScrollerView.trailingAnchor.constraint(equalTo: contentStageView.trailingAnchor),
            scrollerTop,
            webViewportScrollerView.bottomAnchor.constraint(equalTo: contentStageView.bottomAnchor),
            webViewportScrollerView.widthAnchor.constraint(equalToConstant: WebViewportScrollerView.stripWidth)
        ])
        webViewportScrollerView.onScrollToY = { [weak self] targetY in
            self?.activeTab?.scrollToY(targetY)
        }
        elasticScrollEngine.onOverscrollChanged = { [weak self] overscrollY in
            guard let self else { return }
            self.webViewportScrollerView.updateOverscrollY(overscrollY)
            self.pullToRefreshView.contentTopInset = self.isHTMLFullscreenActive ? 0 : self.toolbarStackHeight
            let pageBg = self.activeTab?.pageBackgroundColor
            self.pullToRefreshView.setReveal(
                overscrollY,
                fill: (pageBg?.alphaComponent ?? 0) > 0.5 ? pageBg! : self.defaultWebPrepaintCanvasColor
            )
        }

        // 4b-3. Native Safari "Click to Exit Full Screen" frosted-glass overlay shown in the owning tab while
        //       its video is playing in a separate Full Screen Space.
        contentStageView.addSubview(htmlFullscreenTabOverlay)
        NSLayoutConstraint.activate([
            htmlFullscreenTabOverlay.leadingAnchor.constraint(equalTo: contentStageView.leadingAnchor),
            htmlFullscreenTabOverlay.trailingAnchor.constraint(equalTo: contentStageView.trailingAnchor),
            htmlFullscreenTabOverlay.topAnchor.constraint(equalTo: webViewportScrollerView.topAnchor),
            htmlFullscreenTabOverlay.bottomAnchor.constraint(equalTo: contentStageView.bottomAnchor)
        ])
        htmlFullscreenTabOverlay.onExitRequested = { [weak self] in
            self?.exitHTMLFullscreenFromTabOverlay()
        }

        // 4c. Native Start Page (`safarium://start`) full-bleed behind the 52pt frosted toolbar so its color & wallpaper match seamlessly
        startPageView.isHidden = true
        contentStageView.addSubview(startPageView)
        let spTrailing = startPageView.trailingAnchor.constraint(equalTo: contentStageView.trailingAnchor)
        self.startPageTrailingConstraint = spTrailing
        NSLayoutConstraint.activate([
            startPageView.leadingAnchor.constraint(equalTo: contentStageView.leadingAnchor),
            spTrailing,
            startPageView.topAnchor.constraint(equalTo: contentStageView.topAnchor),
            startPageView.bottomAnchor.constraint(equalTo: contentStageView.bottomAnchor)
        ])

        // 4c-1b. Native Safari History Page (`safarium://history`) full-bleed behind the 52pt frosted toolbar
        historyPageView.isHidden = true
        contentStageView.addSubview(historyPageView)
        NSLayoutConstraint.activate([
            historyPageView.leadingAnchor.constraint(equalTo: contentStageView.leadingAnchor),
            historyPageView.trailingAnchor.constraint(equalTo: contentStageView.trailingAnchor),
            historyPageView.topAnchor.constraint(equalTo: contentStageView.topAnchor),
            historyPageView.bottomAnchor.constraint(equalTo: contentStageView.bottomAnchor)
        ])

        // 4c-1c. Native Inspect & Remote Debugging Page (`chrome://inspect` & `chrome://inspect/#remote-debugging`)
        inspectPageView.isHidden = true
        contentStageView.addSubview(inspectPageView)
        NSLayoutConstraint.activate([
            inspectPageView.leadingAnchor.constraint(equalTo: contentStageView.leadingAnchor),
            inspectPageView.trailingAnchor.constraint(equalTo: contentStageView.trailingAnchor),
            inspectPageView.topAnchor.constraint(equalTo: contentStageView.topAnchor),
            inspectPageView.bottomAnchor.constraint(equalTo: contentStageView.bottomAnchor)
        ])

        // 4c-2. Native Safari page load error view full-bleed behind the 52pt frosted toolbar
        pageLoadErrorView.isHidden = true
        contentStageView.addSubview(pageLoadErrorView)
        NSLayoutConstraint.activate([
            pageLoadErrorView.leadingAnchor.constraint(equalTo: contentStageView.leadingAnchor),
            pageLoadErrorView.trailingAnchor.constraint(equalTo: contentStageView.trailingAnchor),
            pageLoadErrorView.topAnchor.constraint(equalTo: contentStageView.topAnchor),
            pageLoadErrorView.bottomAnchor.constraint(equalTo: contentStageView.bottomAnchor)
        ])

        swipeNavigationController.attach(stageView: contentStageView, targetPageView: webContentHost)
        swipeNavigationController.fallbackBackgroundProvider = { [weak self] in
            self?.activeTab?.pageBackgroundColor
        }
        swipeNavigationController.topContentInsetProvider = { [weak self] in
            self?.toolbarStackHeight ?? SafariMetrics.toolbarHeight
        }
        navigationTransitionCoordinator.attach(stageView: contentStageView, anchorAbove: pageLoadErrorView)
        navigationTransitionCoordinator.topContentInsetProvider = { [weak self] in
            self?.toolbarStackHeight ?? SafariMetrics.toolbarHeight
        }
        navigationTransitionCoordinator.onWillRevealTransition = { [weak self] tabID in
            guard let self, let tab = self.activeTab, tab.tabID == tabID else { return }
            if self.deferredRevealWebToolbarSyncTabID == tabID {
                self.deferredRevealWebToolbarSyncTabID = nil
                self.applyActiveWebToolbarChrome(for: tab, animated: true)
            }
        }

        // 4d. Scrubbable Pinch-to-Tab-Overview grid overlay below the 52pt toolbar (+ Separate tab strip when active)
        tabOverviewView.isHidden = true
        contentStageView.addSubview(tabOverviewView)
        let ovTop = tabOverviewView.topAnchor.constraint(equalTo: contentStageView.topAnchor, constant: SafariMetrics.toolbarHeight)
        self.tabOverviewTopConstraint = ovTop
        NSLayoutConstraint.activate([
            tabOverviewView.leadingAnchor.constraint(equalTo: contentStageView.leadingAnchor),
            tabOverviewView.trailingAnchor.constraint(equalTo: contentStageView.trailingAnchor),
            ovTop,
            tabOverviewView.bottomAnchor.constraint(equalTo: contentStageView.bottomAnchor)
        ])

        // 5. Progressive macOS 27 frosted / Liquid Glass backdrop in `mainPaneView` beneath `toolbarBarView`.
        //    In Vertical tab layout, expands full-height and masks to a single seamless L-shape covering both
        //    the top toolbar and the left vertical tab rail.
        mainPaneView.addSubview(toolbarFrostView)
        let frostH = toolbarFrostView.heightAnchor.constraint(equalToConstant: ToolbarGlassView.activeTotalHeight)
        let frostBottom = toolbarFrostView.bottomAnchor.constraint(equalTo: mainPaneView.bottomAnchor)
        frostBottom.isActive = false
        self.toolbarFrostHeightConstraint = frostH
        self.toolbarFrostBottomConstraint = frostBottom
        NSLayoutConstraint.activate([
            toolbarFrostView.leadingAnchor.constraint(equalTo: mainPaneView.leadingAnchor),
            toolbarFrostView.trailingAnchor.constraint(equalTo: mainPaneView.trailingAnchor),
            toolbarFrostView.topAnchor.constraint(equalTo: mainPaneView.topAnchor),
            frostH
        ])

        let overviewCover = tabOverviewView.toolbarBackdrop
        mainPaneView.addSubview(overviewCover)
        NSLayoutConstraint.activate([
            overviewCover.leadingAnchor.constraint(equalTo: tabOverviewView.leadingAnchor),
            overviewCover.trailingAnchor.constraint(equalTo: tabOverviewView.trailingAnchor),
            overviewCover.topAnchor.constraint(equalTo: contentStageView.topAnchor),
            overviewCover.bottomAnchor.constraint(equalTo: tabOverviewView.topAnchor)
        ])

        // 6. Exact 52pt unified toolbar
        toolbarBarView.translatesAutoresizingMaskIntoConstraints = false
        toolbarBarView.wantsLayer = true
        toolbarBarView.layer?.masksToBounds = false
        mainPaneView.addSubview(toolbarBarView)
        // Float the vertical Liquid Glass tab capsule cleanly above toolbarFrostView on the left edge.
        mainPaneView.addSubview(verticalTabRailView, positioned: .above, relativeTo: overviewCover)
        NSLayoutConstraint.activate([
            toolbarBarView.leadingAnchor.constraint(equalTo: mainPaneView.leadingAnchor),
            toolbarBarView.trailingAnchor.constraint(equalTo: mainPaneView.trailingAnchor),
            toolbarBarView.topAnchor.constraint(equalTo: mainPaneView.topAnchor),
            toolbarBarView.heightAnchor.constraint(equalToConstant: SafariMetrics.toolbarHeight)
        ])

        // 6b. Separate Tab Strip (shown directly beneath the 52pt toolbar when Tab Layout == "separate")
        // Positioned BELOW `toolbarBarView` in z-order so it slides cleanly out from behind the toolbar!
        separateTabStripView.translatesAutoresizingMaskIntoConstraints = false
        separateTabStripView.isHidden = true
        mainPaneView.addSubview(separateTabStripView, positioned: .below, relativeTo: toolbarBarView)
        let sepH = separateTabStripView.heightAnchor.constraint(equalToConstant: 0)
        self.separateTabStripHeightConstraint = sepH
        let sepTrailing = separateTabStripView.trailingAnchor.constraint(equalTo: mainPaneView.trailingAnchor)
        self.separateTabStripTrailingConstraint = sepTrailing
        NSLayoutConstraint.activate([
            separateTabStripView.leadingAnchor.constraint(equalTo: mainPaneView.leadingAnchor),
            sepTrailing,
            separateTabStripView.topAnchor.constraint(equalTo: toolbarBarView.bottomAnchor),
            sepH
        ])

        // 6b1. Favorites Bar (View > Show Favorites Bar, ⇧⌘B) under the toolbar / separate tab strip.
        favoritesBarView.translatesAutoresizingMaskIntoConstraints = false
        favoritesBarView.isHidden = true
        mainPaneView.addSubview(favoritesBarView)
        let favH = favoritesBarView.heightAnchor.constraint(equalToConstant: 0)
        self.favoritesBarHeightConstraint = favH
        let favTrailing = favoritesBarView.trailingAnchor.constraint(equalTo: mainPaneView.trailingAnchor)
        self.favoritesBarTrailingConstraint = favTrailing
        NSLayoutConstraint.activate([
            favoritesBarView.leadingAnchor.constraint(equalTo: mainPaneView.leadingAnchor),
            favTrailing,
            favoritesBarView.topAnchor.constraint(equalTo: separateTabStripView.bottomAnchor),
            favH
        ])
        favoritesBarView.onOpenURL = { [weak self] url, newTab in
            self?.openURL(url, inTabID: nil, newTab: newTab)
        }
        favoritesBarView.onOpenStartPage = { [weak self] in
            guard let self, let startURL = URL(string: "safarium://start") else { return }
            self.navigateActiveTab(to: startURL)
        }

        describedExtensionBanner.translatesAutoresizingMaskIntoConstraints = false
        describedExtensionBanner.isHidden = true
        mainPaneView.addSubview(describedExtensionBanner, positioned: .below, relativeTo: toolbarBarView)
        let describedHeight = describedExtensionBanner.heightAnchor.constraint(equalToConstant: 0)
        describedExtensionBannerHeight = describedHeight
        NSLayoutConstraint.activate([
            describedExtensionBanner.leadingAnchor.constraint(equalTo: verticalTabRailView.trailingAnchor),
            describedExtensionBanner.trailingAnchor.constraint(equalTo: mainPaneView.trailingAnchor),
            describedExtensionBanner.topAnchor.constraint(equalTo: favoritesBarView.bottomAnchor),
            describedHeight
        ])

        notifyMeBanner.translatesAutoresizingMaskIntoConstraints = false
        notifyMeBanner.isHidden = true
        mainPaneView.addSubview(notifyMeBanner, positioned: .below, relativeTo: toolbarBarView)
        let notifyHeight = notifyMeBanner.heightAnchor.constraint(equalToConstant: 0)
        notifyMeBannerHeight = notifyHeight
        NSLayoutConstraint.activate([
            notifyMeBanner.leadingAnchor.constraint(equalTo: verticalTabRailView.trailingAnchor),
            notifyMeBanner.trailingAnchor.constraint(equalTo: mainPaneView.trailingAnchor),
            notifyHeight
        ])
        if !isPrivate && engine.isRealChromium {
            NotificationCenter.default.addObserver(
                self, selector: #selector(notifyMeTasksDidChange), name: NotifyMeService.tasksDidChange, object: nil
            )
        }

        // Page problem notice (renderer crash / hung page) positioned above the webview so it pushes page content down.
        mainPaneView.addSubview(pageProblemBanner, positioned: .below, relativeTo: toolbarBarView)
        let problemHeight = pageProblemBanner.heightAnchor.constraint(equalToConstant: 0)
        pageProblemBannerHeight = problemHeight
        NSLayoutConstraint.activate([
            pageProblemBanner.leadingAnchor.constraint(equalTo: verticalTabRailView.trailingAnchor),
            pageProblemBanner.trailingAnchor.constraint(equalTo: mainPaneView.trailingAnchor),
            pageProblemBanner.topAnchor.constraint(equalTo: notifyMeBanner.bottomAnchor),
            problemHeight
        ])
        pageProblemBanner.onAction = { [weak self] kind, tabID in
            guard let self, kind == .unresponsive,
                  let tab = self.tabs.first(where: { $0.tabID == tabID }) else { return }
            self.userTerminatedRendererTabIDs.insert(tabID)
            tab.terminateUnresponsiveRenderer()
        }
        pageProblemBanner.onVisibilityChanged = { [weak self] in
            self?.updateSetupBannerLayout()
        }

        // 6c. Exact macOS 27.3 Safari Full-Width `43 pt` Find Banner (`⌘F` / `⌘G` / `⌘⇧G`)
        // Positioned below the extension preview and BELOW `toolbarBarView` in z-order so it slides
        // cleanly out from behind the toolbar / favorites bar without ever clipping over toolbar controls.
        findBarView.translatesAutoresizingMaskIntoConstraints = false
        findBarView.isHidden = true
        mainPaneView.addSubview(findBarView, positioned: .below, relativeTo: toolbarBarView)
        let findH = findBarView.heightAnchor.constraint(equalToConstant: 0)
        self.findBarHeightConstraint = findH
        let findTrailing = findBarView.trailingAnchor.constraint(equalTo: mainPaneView.trailingAnchor)
        self.findBarTrailingConstraint = findTrailing
        NSLayoutConstraint.activate([
            findBarView.leadingAnchor.constraint(equalTo: verticalTabRailView.trailingAnchor),
            findTrailing,
            findBarView.topAnchor.constraint(equalTo: describedExtensionBanner.bottomAnchor),
            findH
        ])
        notifyMeBanner.topAnchor.constraint(equalTo: findBarView.bottomAnchor).isActive = true

        toolbarBottomHairline.translatesAutoresizingMaskIntoConstraints = false
        toolbarBottomHairline.wantsLayer = true
        toolbarBottomHairline.isHidden = true
        mainPaneView.addSubview(toolbarBottomHairline)
        NSLayoutConstraint.activate([
            toolbarBottomHairline.leadingAnchor.constraint(equalTo: mainPaneView.leadingAnchor),
            toolbarBottomHairline.trailingAnchor.constraint(equalTo: mainPaneView.trailingAnchor),
            toolbarBottomHairline.topAnchor.constraint(equalTo: findBarView.bottomAnchor, constant: -0.5),
            toolbarBottomHairline.heightAnchor.constraint(equalToConstant: 0.5)
        ])

        // 6b2. Passthrough SDR clamp overlays over the toolbar and vertical tab rail when Disable HDR is enabled in Glass mode.
        mainPaneView.addSubview(toolbarSDRClampOverlay, positioned: .above, relativeTo: toolbarBarView)
        NSLayoutConstraint.activate([
            toolbarSDRClampOverlay.leadingAnchor.constraint(equalTo: mainPaneView.leadingAnchor),
            toolbarSDRClampOverlay.trailingAnchor.constraint(equalTo: mainPaneView.trailingAnchor),
            toolbarSDRClampOverlay.topAnchor.constraint(equalTo: mainPaneView.topAnchor),
            toolbarSDRClampOverlay.bottomAnchor.constraint(equalTo: favoritesBarView.bottomAnchor)
        ])
        mainPaneView.addSubview(verticalRailSDRClampOverlay, positioned: .above, relativeTo: verticalTabRailView)
        NSLayoutConstraint.activate([
            verticalRailSDRClampOverlay.leadingAnchor.constraint(equalTo: verticalTabRailView.leadingAnchor),
            verticalRailSDRClampOverlay.trailingAnchor.constraint(equalTo: verticalTabRailView.trailingAnchor),
            verticalRailSDRClampOverlay.topAnchor.constraint(equalTo: verticalTabRailView.topAnchor),
            verticalRailSDRClampOverlay.bottomAnchor.constraint(equalTo: verticalTabRailView.bottomAnchor)
        ])
        let initialDisableHDR = BrowserSettings.shared.isToolbarGlassHDRDisabled
        toolbarSDRClampOverlay.isClampActive = initialDisableHDR
        verticalRailSDRClampOverlay.isClampActive = initialDisableHDR && !verticalTabRailView.isHidden

        // 6b3. Distraction Control HDR sand-cloud overlay above toolbarFrostView & toolbarBarView so
        //      billowing particles float smoothly upward over the toolbar without hard-clipping at y = 52.
        distractionDustOverlayView.translatesAutoresizingMaskIntoConstraints = false
        mainPaneView.addSubview(distractionDustOverlayView)
        NSLayoutConstraint.activate([
            distractionDustOverlayView.leadingAnchor.constraint(equalTo: mainPaneView.leadingAnchor),
            distractionDustOverlayView.trailingAnchor.constraint(equalTo: mainPaneView.trailingAnchor),
            distractionDustOverlayView.topAnchor.constraint(equalTo: mainPaneView.topAnchor),
            distractionDustOverlayView.bottomAnchor.constraint(equalTo: mainPaneView.bottomAnchor)
        ])

        // 6d. Native Tahoe Liquid Glass "Customize Toolbar…" Sheet (slides beneath the 52pt toolbar)
        customizeToolbarSheet.translatesAutoresizingMaskIntoConstraints = false
        customizeToolbarSheet.isHidden = true
        mainPaneView.addSubview(customizeToolbarSheet)
        NSLayoutConstraint.activate([
            customizeToolbarSheet.leadingAnchor.constraint(equalTo: mainPaneView.leadingAnchor),
            customizeToolbarSheet.trailingAnchor.constraint(equalTo: mainPaneView.trailingAnchor),
            customizeToolbarSheet.topAnchor.constraint(equalTo: toolbarBarView.bottomAnchor),
            customizeToolbarSheet.bottomAnchor.constraint(equalTo: mainPaneView.bottomAnchor)
        ])

        // Left Group 1: `[sidebar | v]` (`64 × 36 pt` at `x = 95, y = 8`) mounted in `rootView` ABOVE `sidebarView`
        // so it glides smoothly on top of the incoming/outgoing sidebar with ZERO occlusion or pop!
        sidebarCluster.addArrangedView(sidebarCapsule)
        rootView.addSubview(sidebarCluster, positioned: .above, relativeTo: sidebarView)
        ToolbarGlassHDRGuard.shared.register(sidebarCluster)
        ToolbarGlassHDRGuard.shared.register(backForwardCluster)
        ToolbarGlassHDRGuard.shared.register(privacyShieldCluster)
        ToolbarGlassHDRGuard.shared.register(leftCustomActionCluster)
        ToolbarGlassHDRGuard.shared.register(rightGlassContainer)

        // Extension Zone 0 (afterSidebar): between Sidebar and Back/Forward
        let afterSidebarExt = extensionsCoordinator.capsule(for: .afterSidebar)
        toolbarBarView.addSubview(afterSidebarExt)

        // Left Group 2: `[ < ]` / `[ < | > ]` — completely hidden (width 0) when no Back/Forward history (`#56`)
        backForwardCluster.addArrangedView(backForwardCapsule)
        backForwardCluster.isHidden = true
        backForwardCluster.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        backForwardCapsule.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        toolbarBarView.addSubview(backForwardCluster)
        backForwardCapsule.setHidden(true, for: "back", animated: false)
        backForwardCapsule.setHidden(true, for: "forward", animated: false)

        // Left Privacy Shield button (shows live per-site Privacy Popover)
        privacyShieldCluster.addArrangedView(privacyShieldCapsule)
        privacyShieldCluster.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        privacyShieldCapsule.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        toolbarBarView.addSubview(privacyShieldCluster)

        // Left Custom Actions Group (optional/moved buttons placed on the left side via Customize Toolbar…)
        leftCustomActionCluster.addArrangedView(leftCustomActionCapsule)
        leftCustomActionCluster.isHidden = true
        leftCustomActionCluster.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        leftCustomActionCapsule.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        for actionID in CustomizableToolbarItemID.allMovableActions {
            leftCustomActionCapsule.setHidden(true, for: actionID.rawValue, animated: false)
        }
        toolbarBarView.addSubview(leftCustomActionCluster)

        // Extension Zone 1 (leftOfAddressBar): default zone between Back/Forward and Address/Tab bar
        let leftExt = extensionsCoordinator.capsule(for: .leftOfAddressBar)
        toolbarBarView.addSubview(leftExt)

        // Center: Unified 36pt address bar / continuous multi-tab track
        toolbarBarView.addSubview(tabAddressBar)

        // Extension Zone 2 (rightOfAddressBar): between Address/Tab bar and Right Actions capsule
        let rightExt = extensionsCoordinator.capsule(for: .rightOfAddressBar)
        toolbarBarView.addSubview(rightExt)

        // Right Group: Unified 4-icon Liquid Glass capsule (`155 × 36 pt`)
        rightGlassContainer.addArrangedView(rightActionCapsule)
        toolbarBarView.addSubview(rightGlassContainer)

        // Extension Zone 3 (trailing): far right edge of toolbar after Right Actions capsule
        let trailingExt = extensionsCoordinator.capsule(for: .trailing)
        toolbarBarView.addSubview(trailingExt)

        // Everything between the window edges is one chain; `rebuildToolbarChain()` links the views in the order the user
        // chose and `applyToolbarChainConstants` supplies the gaps. Only widths and vertical metrics live here.
        toolbarBarView.addLayoutGuide(sidebarSlotGuide)
        let sidebarSlotWidth = sidebarSlotGuide.widthAnchor.constraint(equalToConstant: effectiveSidebarCapsuleWidth)
        self.sidebarSlotWidthConstraint = sidebarSlotWidth

        let afterSidebarWidth = afterSidebarExt.widthAnchor.constraint(equalToConstant: 0)
        self.afterSidebarExtWidthConstraint = afterSidebarWidth
        let bfWidth = backForwardCluster.widthAnchor.constraint(equalToConstant: 0)
        self.backForwardWidthConstraint = bfWidth
        let shieldWidth = privacyShieldCluster.widthAnchor.constraint(equalToConstant: SafariMetrics.glassButtonSize)
        self.privacyShieldWidthConstraint = shieldWidth
        let leftCustomWidth = leftCustomActionCluster.widthAnchor.constraint(equalToConstant: 0)
        self.leftCustomActionWidthConstraint = leftCustomWidth
        let leftExtWidth = leftExt.widthAnchor.constraint(equalToConstant: 0)
        self.leftExtWidthConstraint = leftExtWidth
        let rightExtWidth = rightExt.widthAnchor.constraint(equalToConstant: 0)
        self.rightExtWidthConstraint = rightExtWidth
        let trailingExtWidth = trailingExt.widthAnchor.constraint(equalToConstant: 0)
        self.trailingExtWidthConstraint = trailingExtWidth

        NSLayoutConstraint.activate([
            sidebarSlotWidth,
            sidebarCluster.leadingAnchor.constraint(equalTo: sidebarSlotGuide.leadingAnchor),
            sidebarCluster.topAnchor.constraint(equalTo: toolbarBarView.topAnchor, constant: SafariMetrics.glassButtonTopInset),
            sidebarCluster.heightAnchor.constraint(equalToConstant: SafariMetrics.glassButtonSize),

            afterSidebarExt.topAnchor.constraint(equalTo: toolbarBarView.topAnchor, constant: SafariMetrics.glassButtonTopInset),
            afterSidebarWidth,
            afterSidebarExt.heightAnchor.constraint(equalToConstant: SafariMetrics.glassButtonSize),

            backForwardCluster.topAnchor.constraint(equalTo: toolbarBarView.topAnchor, constant: SafariMetrics.glassButtonTopInset),
            bfWidth,
            backForwardCluster.heightAnchor.constraint(equalToConstant: SafariMetrics.glassButtonSize),

            privacyShieldCluster.topAnchor.constraint(equalTo: toolbarBarView.topAnchor, constant: SafariMetrics.glassButtonTopInset),
            shieldWidth,
            privacyShieldCluster.heightAnchor.constraint(equalToConstant: SafariMetrics.glassButtonSize),

            leftCustomActionCluster.topAnchor.constraint(equalTo: toolbarBarView.topAnchor, constant: SafariMetrics.glassButtonTopInset),
            leftCustomWidth,
            leftCustomActionCluster.heightAnchor.constraint(equalToConstant: SafariMetrics.glassButtonSize),

            leftExt.topAnchor.constraint(equalTo: toolbarBarView.topAnchor, constant: SafariMetrics.glassButtonTopInset),
            leftExtWidth,
            leftExt.heightAnchor.constraint(equalToConstant: SafariMetrics.glassButtonSize),

            trailingExt.topAnchor.constraint(equalTo: toolbarBarView.topAnchor, constant: SafariMetrics.glassButtonTopInset),
            trailingExtWidth,
            trailingExt.heightAnchor.constraint(equalToConstant: SafariMetrics.glassButtonSize),

            rightGlassContainer.topAnchor.constraint(equalTo: toolbarBarView.topAnchor, constant: SafariMetrics.glassButtonTopInset),
            rightGlassContainer.heightAnchor.constraint(equalToConstant: SafariMetrics.glassButtonSize),

            rightExt.topAnchor.constraint(equalTo: toolbarBarView.topAnchor, constant: SafariMetrics.glassButtonTopInset),
            rightExtWidth,
            rightExt.heightAnchor.constraint(equalToConstant: SafariMetrics.glassButtonSize),

            tabAddressBar.topAnchor.constraint(equalTo: toolbarBarView.topAnchor, constant: SafariMetrics.tabBarTopInset),
            tabAddressBar.heightAnchor.constraint(equalToConstant: SafariMetrics.tabPillHeight)
        ])
        rebuildToolbarChain()

        let dragView = ToolbarWindowDragView()
        dragView.translatesAutoresizingMaskIntoConstraints = false
        toolbarBarView.addSubview(dragView, positioned: .below, relativeTo: afterSidebarExt)
        NSLayoutConstraint.activate([
            dragView.leadingAnchor.constraint(equalTo: toolbarBarView.leadingAnchor),
            dragView.trailingAnchor.constraint(equalTo: toolbarBarView.trailingAnchor),
            dragView.topAnchor.constraint(equalTo: toolbarBarView.topAnchor),
            dragView.heightAnchor.constraint(equalToConstant: SafariMetrics.toolbarHeight)
        ])

        if let downloadsBtn = rightActionCapsule.button(for: "downloads") {
            downloadController.attach(window: window, downloadsButton: downloadsBtn, capsule: rightActionCapsule)
            downloadController.onCancelDownload = { [weak self] downloadID in
                self?.engine.cancelDownload(id: downloadID)
                self?.releaseDownloadHost(downloadID)
            }
            downloadController.onPauseDownload = { [weak self] downloadID in
                self?.engine.pauseDownload(id: downloadID)
            }
            downloadController.onResumeDownload = { [weak self] downloadID in
                self?.engine.resumeDownload(id: downloadID) ?? false
            }
            downloadController.onRetryDownload = { [weak self] url in
                self?.activeTab?.startDownload(at: url)
            }
            downloadController.onToolbarVisibilityChanged = { [weak self] animated in
                self?.applyToolbarCustomization(animated: animated, refreshSheet: false)
            }
        }

        // Private Browsing Touch ID lock overlay (hidden unless Private window locks)
        privateLockOverlay.translatesAutoresizingMaskIntoConstraints = false
        privateLockOverlay.isHidden = true
        rootView.addSubview(privateLockOverlay)
        NSLayoutConstraint.activate([
            privateLockOverlay.leadingAnchor.constraint(equalTo: rootView.leadingAnchor),
            privateLockOverlay.trailingAnchor.constraint(equalTo: rootView.trailingAnchor),
            privateLockOverlay.topAnchor.constraint(equalTo: rootView.topAnchor),
            privateLockOverlay.bottomAnchor.constraint(equalTo: rootView.bottomAnchor)
        ])

        applyAdaptiveTheme(.defaultLight, animated: false)
        applyTabLayoutPreference(animated: false)
    }

    private func wireCallbacks() {
        chromeController.onThemeDidChange = { [weak self] theme, animated in
            self?.applyAdaptiveTheme(theme, animated: animated)
        }

        if let safariWin = window as? SafariWindow {
            safariWin.onDropURL = { [weak self] url, openInNewTab in
                guard let self else { return }
                self.openURL(
                    url,
                    inTabID: nil,
                    newTab: openInNewTab,
                    activateNewTab: BrowserSettings.shared.activateNewTabsOnOpen
                )
            }
            safariWin.onPerformKeyEquivalent = { [weak self] event in
                self?.handleWindowKeyEquivalent(event) ?? false
            }
        }
        tabAddressBar.onDropURL = { [weak self] url, targetTabID, openInNewTab in
            guard let self else { return }
            self.openURL(
                url,
                inTabID: targetTabID,
                newTab: openInNewTab,
                activateNewTab: BrowserSettings.shared.activateNewTabsOnOpen
            )
        }
        rightActionCapsule.dropTargetSpecIDs = ["newTab"]
        rightActionCapsule.onDropURLOnSpec = { [weak self] specID, url in
            guard let self, specID == "newTab" else { return }
            self.openURL(
                url,
                inTabID: nil,
                newTab: true,
                activateNewTab: BrowserSettings.shared.activateNewTabsOnOpen
            )
        }
        leftCustomActionCapsule.dropTargetSpecIDs = ["newTab"]
        leftCustomActionCapsule.onDropURLOnSpec = { [weak self] specID, url in
            guard let self, specID == "newTab" else { return }
            self.openURL(
                url,
                inTabID: nil,
                newTab: true,
                activateNewTab: BrowserSettings.shared.activateNewTabsOnOpen
            )
        }
        nativeVideoOverlay.scrollForwardTarget = webContentHost
        nativeVideoOverlay.onVideoCommand = { [weak self] tabID, videoID, cmd, val in
            guard let self, let tab = self.tabs.first(where: { $0.tabID == tabID }) else { return }
            let valStr = val.map { String($0) } ?? "null"
            tab.executeJavaScript("window.__safariumVideoCmd && window.__safariumVideoCmd(\(JSStringLiteral.make(videoID)), \(JSStringLiteral.make(cmd)), \(valStr));")
        }

        tabAddressBar.onSelectTab = { [weak self] id in
            self?.tabHoverPreviewController.dismiss(animated: false)
            self?.dismissAddressBarPopover()
            if let idx = self?.tabs.firstIndex(where: { $0.tabID == id }) {
                self?.selectTab(at: idx)
            }
        }
        tabAddressBar.onModifyTabSelection = { [weak self] id, modifiers in
            self?.tabHoverPreviewController.dismiss(animated: false)
            self?.dismissAddressBarPopover()
            self?.handleModifyTabSelection(tabID: id, modifiers: modifiers)
        }
        tabAddressBar.onCloseTab = { [weak self] id in
            self?.tabHoverPreviewController.dismiss(animated: false)
            if let idx = self?.tabs.firstIndex(where: { $0.tabID == id }) {
                self?.closeTab(at: idx)
            }
        }
        tabAddressBar.onTabHoverChanged = { [weak self] id, anchorView, hovered in
            self?.handleTabHoverPreview(tabID: id, anchorView: anchorView, hovered: hovered, isVertical: false)
        }
        tabHoverPreviewController.onSelectTab = { [weak self] id in
            guard let self, let idx = self.tabs.firstIndex(where: { $0.tabID == id }) else { return }
            self.selectTab(at: idx)
        }
        tabHoverPreviewController.onCloseTab = { [weak self] id in
            guard let self, self.tabs.count > 1, let idx = self.tabs.firstIndex(where: { $0.tabID == id }) else { return }
            self.closeTab(at: idx)
        }
        tabAddressBar.onReorderTabs = { [weak self] orderedIDs in
            self?.reorderTabs(matchingOrder: orderedIDs)
        }
        tabAddressBar.canTearOffSingleTab = { true }
        tabAddressBar.onBeginTabTearOff = { [weak self] tabID, pillRectInScreen, cursorOffsetInPill, mouseScreen in
            self?.beginTabTearOff(
                tabID: tabID,
                pillRectInScreen: pillRectInScreen,
                cursorOffsetInPill: cursorOffsetInPill,
                mouseScreen: mouseScreen
            )
        }
        tabAddressBar.onSubmitURLString = { [weak self] input in
            guard let self else { return }
            self.dismissAddressBarPopover()
            let trimmedInput = input.trimmingCharacters(in: .whitespacesAndNewlines)
            let normalized = URLInputNormalizer.normalize(trimmedInput, isPrivate: self.isPrivate)
            if SXBrowserTab.promptForExternalURL(normalized, in: self.window) {
                self.tabAddressBar.endAddressEditing(restoreURL: true)
                return
            }
            if !trimmedInput.isEmpty && !self.isPrivate {
                let lower = trimmedInput.lowercased()
                let isDirectURL = !trimmedInput.contains(where: { $0.isWhitespace }) && (
                    lower.contains("://") || lower.contains(".") || lower == "localhost" || lower.hasPrefix("localhost:")
                )
                if isDirectURL {
                    SuggestionUsageStore.shared.recordURLSelection(
                        query: trimmedInput,
                        url: normalized,
                        title: "",
                        isPrivate: false
                    )
                } else {
                    SuggestionUsageStore.shared.recordSearchSelection(
                        query: trimmedInput,
                        searchQuery: trimmedInput,
                        isPrivate: false
                    )
                }
            }
            let wasInOverview = self.tabOverviewView.isPresented || self.overviewOpenTarget
            if wasInOverview {
                self.overviewOpenTarget = false
                self.updateToolbarForTabOverview(false)
                self.tabOverviewView.closeAnimated()
                self.createNewTab(url: normalized, activate: true)
                return
            }
            if let tab = self.activeTab {
                self.snapshotBeforeLeavingCurrentPage(for: tab)
                self.tabLoadErrors.removeValue(forKey: tab.tabID)
            }
            self.activeTab?.loadInput(input)
            self.updateStartPageVisibility()
            self.activeTab?.focusWebContent()
        }
        tabAddressBar.onReloadOrStop = { [weak self] in
            guard let self, let tab = self.activeTab else { return }
            if tab.isLoading {
                tab.stopLoading()
            } else {
                self.performReload(for: tab)
            }
        }

        swipeNavigationController.canGoBack = { [weak self] in
            guard let self, let tab = self.activeTab else { return false }
            guard tab.canGoBack || self.canSwipeBackToClose(tab) else { return false }
            if !tab.isNativeInternalPage && tab.canScrollLeft { return false }
            return true
        }
        swipeNavigationController.canGoForward = { [weak self] in
            guard let tab = self?.activeTab, tab.canGoForward else { return false }
            if !tab.isNativeInternalPage && tab.canScrollRight { return false }
            return true
        }
        swipeNavigationController.canScrollHorizontally = { [weak self] direction in
            guard let tab = self?.activeTab, !tab.isNativeInternalPage else { return false }
            if tab.pageScale > 1.01 { return true }
            return direction == .back ? tab.canScrollLeft : tab.canScrollRight
        }
        swipeNavigationController.snapshotForDirection = { [weak self] direction in
            self?.resolveSwipeSnapshot(for: direction)
        }
        swipeNavigationController.onCommitNavigation = { [weak self] direction in
            guard let self else { return }
            switch direction {
            case .back:
                if let tab = self.activeTab, !tab.canGoBack, self.canSwipeBackToClose(tab) {
                    self.closeActiveTab()
                } else {
                    self.navigateBackInActiveTab()
                }
            case .forward:
                self.navigateForwardInActiveTab()
            }
        }
        tabAddressBar.onToggleTabMute = { [weak self] tabID in
            guard let tab = self?.tabs.first(where: { $0.tabID == tabID }) else { return }
            tab.setAudioMuted(!tab.isAudioMuted)
        }
        tabAddressBar.onShowPageMenu = { [weak self] anchor in
            self?.showPageMenu(relativeTo: anchor)
        }
        tabAddressBar.onDistractionControlCancel = { [weak self] in
            self?.finishDistractionControl(commit: false)
        }
        tabAddressBar.onDistractionControlDone = { [weak self] in
            self?.finishDistractionControl(commit: true)
        }
        tabAddressBar.onAddressFocusChanged = { [weak self] focused in
            guard let self else { return }
            if focused {
                // On Start Page, Favorites are already shown full-screen; show popover over loaded webpages (05_addressbar_popover_top.png).
                // Defer briefly so Core Animation commits frame 0 of focus-glide & ring animations to the render server before the popover opens.
                if self.activeTab?.isStartPage != true {
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.04) { [weak self] in
                        guard let self,
                              self.tabAddressBar.isAddressBarEditing,
                              self.activeTab?.isStartPage != true,
                              !self.addressBarPopover.isShown else { return }
                        self.showAddressBarPopover()
                    }
                } else {
                    self.dismissAddressBarPopover()
                }
            } else {
                self.dismissAddressBarPopover()
            }
        }
        tabAddressBar.onAddressQueryChanged = { [weak self] query in
            guard let self else { return }
            let trimmed = query.trimmingCharacters(in: .whitespacesAndNewlines)
            if self.activeTab?.isStartPage == true && trimmed.isEmpty {
                self.dismissAddressBarPopover()
                return
            }
            if !self.addressBarPopover.isShown && !trimmed.isEmpty {
                self.showAddressBarPopover(initialQuery: query)
            } else {
                self.addressBarPopover.update(
                    query: query,
                    isDark: self.chromeController.currentTheme.prefersLightInk,
                    isPrivate: self.isPrivate
                )
            }
        }
        tabAddressBar.onActivePillLayoutChanged = { [weak self] in
            self?.addressBarPopover.repositionIfShown()
        }
        tabAddressBar.onMoveSelection = { [weak self] delta in
            self?.addressBarPopover.moveSelection(delta: delta)
        }
        tabAddressBar.onCommitSelectedSuggestion = { [weak self] in
            self?.addressBarPopover.commitSelectedSuggestionIfAny() ?? false
        }
        tabAddressBar.onDismissPopoverOnly = { [weak self] in
            guard let self, self.addressBarPopover.isShown else { return false }
            self.dismissAddressBarPopover()
            return true
        }

        sidebarView.onSelectTab = { [weak self] id in
            if let idx = self?.tabs.firstIndex(where: { $0.tabID == id }) {
                self?.selectTab(at: idx)
            }
        }
        sidebarView.onCloseTab = { [weak self] id in
            if let idx = self?.tabs.firstIndex(where: { $0.tabID == id }) {
                self?.closeTab(at: idx)
            }
        }
        sidebarView.onNewTab = { [weak self] in
            guard let self else { return }
            let target = BrowserSettings.shared.resolvedNewTabURL(activeTabURL: self.activeTab?.currentURL)
            self.createNewTab(url: target, activate: true)
        }
        sidebarView.onToggleSidebar = { [weak self] in
            self?.toggleSidebar()
        }
        sidebarView.onSelectURL = { [weak self] urlString in
            if let url = URL(string: urlString) {
                self?.navigateActiveTab(to: url)
            }
        }
        sidebarView.onDropURL = { [weak self] url, targetTabID, openInNewTab in
            guard let self else { return }
            self.openURL(
                url,
                inTabID: targetTabID,
                newTab: openInNewTab,
                activateNewTab: BrowserSettings.shared.activateNewTabsOnOpen
            )
        }

        startPageView.onSelectURL = { [weak self] url in
            self?.navigateActiveTab(to: url)
        }
        startPageView.onHoverURL = { [weak self] url in
            guard let self, !self.isPrivate else { return }
            self.activeTab?.prewarmOrigin(url)
        }
        startPageView.onOpenInNewTab = { [weak self] url in
            self?.createNewTab(url: url, activate: true)
        }
        startPageView.onOpenInNewWindow = { [weak self] url in
            (NSApp.delegate as? AppDelegate)?.openNewWindow(url: url, isPrivate: self?.isPrivate ?? false)
        }
        startPageView.onOpenInNewTabGroup = { [weak self] url in
            self?.createNewTab(url: url, activate: true)
        }
        startPageView.onBackdropColorChanged = { [weak self] _ in
            guard let self, self.activeTab?.isStartPage == true else { return }
            self.applyStartPageChrome(animated: true)
        }
        startPageView.onOpenPrivacyReport = { [weak self] in
            self?.onOpenPrivacyReport?()
        }
        startPageView.onReopenClosedTab = { [weak self] reversedIdx in
            self?.reopenClosedTab(atReversedIndex: reversedIdx)
        }
        startPageView.onClearClosedTabs = { [weak self] in
            self?.clearRecentlyClosedTabs()
        }

        privacyPopover.onToggleSiteProtection = { [weak self] host, enabled in
            guard let self, !host.isEmpty else { return }
            BrowserSettings.shared.setContentBlockersEnabled(enabled, forHost: host)
            let effective = BrowserSettings.shared.preventCrossSiteTracking && enabled
            if let tab = self.activeTab {
                self.resetTabPrivacyStatsBeforeReload(for: tab, overrideProtectionsEnabled: effective)
            }
            self.engine.syncPrivacyPolicy(BrowserSettings.shared.privacyPolicyDictionary())
            self.refreshPrivacyShieldUI()
            if let tab = self.activeTab {
                self.tabAddressBar.beginImmediateReloadFeedback(forTabID: tab.tabID)
                tab.reload()
            }
        }
        privacyPopover.onOpenPrivacyReport = { [weak self] in
            self?.onOpenPrivacyReport?()
        }
        privacyPopover.onOpenWebsiteSettings = { [weak self] _ in
            self?.showWebsiteSettingsPopoverForActiveTab()
        }

        addressBarPopover.onVisibilityChanged = { [weak self] visible in
            guard let self else { return }
            for capsule in [self.sidebarCapsule, self.backForwardCapsule, self.privacyShieldCapsule,
                            self.leftCustomActionCapsule, self.rightActionCapsule] {
                capsule.setTooltipsSuppressed(visible)
            }
        }
        addressBarPopover.onSelectURL = { [weak self] url in
            self?.tabAddressBar.endAddressEditing(restoreURL: false)
            self?.dismissAddressBarPopover()
            self?.navigateActiveTab(to: url)
        }
        addressBarPopover.onOpenInNewTab = { [weak self] url in
            if SXBrowserTab.promptForExternalURL(url, in: self?.window) { return }
            self?.tabAddressBar.endAddressEditing(restoreURL: true)
            self?.dismissAddressBarPopover()
            self?.createNewTab(url: url, activate: true)
        }
        addressBarPopover.onOpenInNewWindow = { [weak self] url in
            if SXBrowserTab.promptForExternalURL(url, in: self?.window) { return }
            self?.tabAddressBar.endAddressEditing(restoreURL: true)
            self?.dismissAddressBarPopover()
            (NSApp.delegate as? AppDelegate)?.openNewWindow(url: url, isPrivate: self?.isPrivate ?? false)
        }
        addressBarPopover.onOpenInNewTabGroup = { [weak self] url in
            if SXBrowserTab.promptForExternalURL(url, in: self?.window) { return }
            self?.tabAddressBar.endAddressEditing(restoreURL: true)
            self?.dismissAddressBarPopover()
            self?.createNewTab(url: url, activate: true)
        }
        addressBarPopover.onSelectSearch = { [weak self] query in
            guard let self else { return }
            self.tabAddressBar.endAddressEditing(restoreURL: false)
            self.dismissAddressBarPopover()
            self.navigateActiveTab(to: URLInputNormalizer.normalize(query, isPrivate: self.isPrivate))
        }
        addressBarPopover.onSwitchToTab = { [weak self] id in
            self?.tabAddressBar.endAddressEditing(restoreURL: true)
            self?.dismissAddressBarPopover()
            if let idx = self?.tabs.firstIndex(where: { $0.tabID == id }) {
                self?.selectTab(at: idx)
            }
        }
        addressBarPopover.onDismissRequested = { [weak self] in
            self?.tabAddressBar.endAddressEditing(restoreURL: true)
            self?.dismissAddressBarPopover()
            self?.window?.makeFirstResponder(nil)
        }
        addressBarPopover.onHighlightedSuggestionChanged = { [weak self] completionText, isExplicitSelection in
            self?.tabAddressBar.applyHighlightedSuggestionCompletion(
                completionText,
                isExplicitSelection: isExplicitSelection
            )
        }

        elasticScrollEngine.onTriggerRefresh = { [weak self] in
            self?.reloadActiveTab()
        }
        elasticScrollEngine.onSyntheticScroll = { [weak self] deltaY, phase in
            self?.dispatchSyntheticMomentumScroll(deltaY, phase: phase)
        }
        elasticScrollEngine.onElasticInteractionChanged = { [weak self] active in
            guard let self else { return }
            self.activeTab?.setScrollInteractionActive(active || self.isTrackpadScrollActive)
        }

        historyPageView.onOpenURL = { [weak self] url, openInNewTab in
            guard let self else { return }
            if openInNewTab {
                self.createNewTab(url: url, activate: true)
            } else {
                self.navigateActiveTab(to: url)
            }
        }
        historyPageView.onClearHistory = { [weak self] in
            guard let self else { return }
            ClearHistorySheetController.present(over: self.window) { [weak self] range in
                AssetLoader.shared.clearHistory(range: range)
                self?.engine.clearWebsiteData { _ in }
            }
        }

        inspectPageView.onSelectSection = { [weak self] section in
            self?.activeTab?.loadURL(section.canonicalURL)
        }
        inspectPageView.onOpenURL = { [weak self] url, openInNewTab in
            guard let self else { return }
            if openInNewTab {
                self.createNewTab(url: url, activate: true)
            } else {
                self.navigateActiveTab(to: url)
            }
        }
        inspectPageView.localTabsProvider = { [weak self] in
            guard let self else { return [] }
            let controllers = NSApp?.windows.compactMap { $0.windowController as? SafariWindowController } ?? []
            let allControllers = controllers.contains(where: { $0 === self }) ? controllers : [self] + controllers
            var snapshots: [InspectLocalTabSnapshot] = []
            for (winIdx, wc) in allControllers.enumerated() {
                for (tabIdx, t) in wc.tabs.enumerated() {
                    snapshots.append(InspectLocalTabSnapshot(
                        tabID: t.tabID,
                        windowIndex: winIdx,
                        title: t.title,
                        urlString: t.currentURL?.absoluteString ?? "about:blank",
                        isPrivate: wc.isPrivate,
                        isActive: wc === self && tabIdx == wc.activeTabIndex
                    ))
                }
            }
            return snapshots
        }
        inspectPageView.extensionsProvider = { [weak self] in
            self?.engine.installedExtensions() ?? []
        }
        inspectPageView.remoteDebuggingStatusProvider = { [weak self] in
            guard let eng = self?.engine else {
                return InspectRemoteDebuggingStatus(activePort: 0, isActive: false, webSocketURL: nil, activePortFilePath: nil)
            }
            return InspectRemoteDebuggingStatus(
                activePort: eng.activeRemoteDebuggingPort,
                isActive: eng.isRemoteDebuggingActive,
                webSocketURL: eng.remoteDebuggingWebSocketURL,
                activePortFilePath: eng.devToolsActivePortFilePath
            )
        }
        inspectPageView.onInspectLocalTab = { [weak self] tabID in
            self?.performActionOnLocalTab(id: tabID) { wc, idx, tab in
                wc.window?.makeKeyAndOrderFront(nil)
                wc.selectTab(at: idx)
                tab.showDevTools()
            }
        }
        inspectPageView.onFocusLocalTab = { [weak self] tabID in
            self?.performActionOnLocalTab(id: tabID) { wc, idx, _ in
                wc.window?.makeKeyAndOrderFront(nil)
                wc.selectTab(at: idx)
            }
        }
        inspectPageView.onReloadLocalTab = { [weak self] tabID in
            self?.performActionOnLocalTab(id: tabID) { _, _, tab in
                tab.reload()
            }
        }
        inspectPageView.onCloseLocalTab = { [weak self] tabID in
            self?.performActionOnLocalTab(id: tabID) { wc, idx, _ in
                wc.closeTab(at: idx)
            }
        }
        inspectPageView.onInspectRemoteTarget = { [weak self] wsURL in
            self?.engine.openDevToolsForRemoteTarget(wsURL: wsURL)
        }
        inspectPageView.onOpenExtensionsSettings = { extID in
            if let appDel = NSApp?.delegate as? AppDelegate {
                appDel.showSettingsWindow(pane: .extensions, selectingExtensionID: extID)
            }
        }
        inspectPageView.onRelaunchApp = {
            if let appDel = NSApp?.delegate as? AppDelegate {
                appDel.relaunchApplication()
            }
        }

        let prewarmInactiveTab: (String) -> Void = { [weak self] id in
            guard let self else { return }
            if let idx = self.tabs.firstIndex(where: { $0.tabID == id }), idx != self.activeTabIndex {
                let targetTab = self.tabs[idx]
                if !targetTab.isNativeInternalPage && self.tabLoadErrors[id] == nil {
                    let activeView = self.activeTab?.contentView
                    if targetTab.contentView.superview !== self.webContentHost {
                        targetTab.attach(to: self.webContentHost)
                    }
                    if let activeView, activeView.superview === self.webContentHost, targetTab.contentView !== activeView {
                        self.webContentHost.addSubview(targetTab.contentView, positioned: .below, relativeTo: activeView)
                    }
                    targetTab.contentView.frame = self.webContentHost.contentFrame
                    targetTab.prewarmHiddenSurfaceForReveal()
                }
            }
        }
        let hideInactiveWebTabs: () -> Void = { [weak self] in
            guard let self else { return }
            let activeID = self.activeTab?.tabID
            let warmSet = Set(self.warmBackgroundTabIDs)
            for tab in self.tabs where tab.tabID != activeID && !tab.isNativeInternalPage {
                if !warmSet.contains(tab.tabID) && !tab.contentView.isHidden {
                    self.setTabViewVisible(tab, visible: false, keepWarm: false)
                }
            }
            if let active = self.activeTab, !active.isNativeInternalPage, self.tabLoadErrors[active.tabID] == nil {
                active.endPageOvershoot()
                active.contentView.frame = self.webContentHost.contentFrame
                self.webContentHost.orderActiveTabFrontmost(active.contentView)
            } else {
                self.webContentHost.orderActiveTabFrontmost(nil)
            }
        }
        tabOverviewView.onPrewarmTabForPinch = { id in
            prewarmInactiveTab(id)
        }
        tabOverviewView.onCancelPinchSelectTab = {
            hideInactiveWebTabs()
        }
        tabOverviewView.onBeginSelectTab = { [weak self] id in
            guard let self else { return }
            self.overviewOpenTarget = false
            self.pendingOverviewDestinationTabID = id
            self.overviewRefreshToken += 1
            self.overviewResizeRecapture?.cancel()
            self.updateToolbarForTabOverview(false)
            if let destTab = self.tabs.first(where: { $0.tabID == id }), destTab.isStartPage {
                if self.startPageView.isHidden {
                    self.startPageView.isHidden = false
                    self.startPageView.flushPendingUpdatesIfVisible()
                }
                self.applyStartPageChrome(animated: true)
            }
            // Lightweight (<1 ms) GPU wake-up behind the opaque overview backdrop so an inactive destination tab
            // composites in parallel during the 180 ms exit zoom without stalling frame 0 on `selectTab`.
            prewarmInactiveTab(id)
        }
        tabOverviewView.onWillBeginExitZoom = { [weak self] _ in
            guard let self else { return }
            // Non-target CALayerHosts are already detached in <0.1 ms by TabOverviewView;
            // defer synchronous Chromium WasHidden(true) teardown until after the exit zoom finishes.
            self.overviewRefreshToken += 1
            self.overviewResizeRecapture?.cancel()
        }
        tabOverviewView.onSelectTab = { [weak self] id in
            guard let self else { return }
            self.overviewOpenTarget = false
            self.pendingOverviewDestinationTabID = id
            self.updateToolbarForTabOverview(false)
            self.pendingOverviewDestinationTabID = nil
            if let idx = self.tabs.firstIndex(where: { $0.tabID == id }), idx != self.activeTabIndex {
                self.selectTab(at: idx, skipOverviewClose: true)
            }
        }
        tabOverviewView.onCloseTab = { [weak self] id in
            guard let self else { return }
            if let idx = self.tabs.firstIndex(where: { $0.tabID == id }) {
                self.liveOverviewMirrorTabIDs.remove(id)
                self.closeTab(at: idx, keepOverviewOpen: true)
                if self.tabOverviewView.isPresented {
                    self.tabOverviewView.update(cards: self.buildOverviewCardModels(), animated: true)
                    self.beginLiveOverviewMirrors()
                }
            }
        }
        tabOverviewView.onNewTab = { [weak self] in
            guard let self else { return }
            let target = BrowserSettings.shared.resolvedNewTabURL(activeTabURL: self.activeTab?.currentURL)
            self.createNewTab(url: target, activate: true)
        }
        tabOverviewView.onDismiss = { [weak self] in
            self?.overviewOpenTarget = false
            self?.pendingOverviewDestinationTabID = nil
            self?.updateToolbarForTabOverview(false)
        }
        tabOverviewView.onPresentationStateChanged = { [weak self] active in
            guard let self else { return }
            if active {
                self.pendingOverviewDestinationTabID = nil
            }
            self.updateToolbarForTabOverview(active)
            if !active {
                self.pendingOverviewDestinationTabID = nil
            }
            self.setOverviewSnapshotCapturePaused(active)
            if !active {
                self.overviewRefreshToken += 1
                self.overviewResizeRecapture?.cancel()
                self.pendingActiveCardFrameRefresh = false
                // Immediately hide any cold prewarmed/mirrored non-active web tabs while keeping tabs in
                // the warm LRU pool live behind `webContentHost`'s opaque divider.
                let activeID = self.activeTab?.tabID
                let warmSet = Set(self.warmBackgroundTabIDs)
                for tab in self.tabs where tab.tabID != activeID && !tab.isNativeInternalPage {
                    if !warmSet.contains(tab.tabID) && !tab.contentView.isHidden {
                        self.setTabViewVisible(tab, visible: false, keepWarm: false)
                    }
                }
                if let activeTab = self.activeTab, !activeTab.isNativeInternalPage, self.tabLoadErrors[activeTab.tabID] == nil {
                    activeTab.endPageOvershoot()
                    activeTab.contentView.frame = self.webContentHost.contentFrame
                    activeTab.contentView.needsLayout = true
                    self.webContentHost.orderActiveTabFrontmost(activeTab.contentView)
                } else {
                    self.webContentHost.orderActiveTabFrontmost(nil)
                }
                DispatchQueue.main.async { [weak self] in
                    guard let self, !self.tabOverviewView.isPresented, !self.tabOverviewView.isTransitioning else { return }
                    self.endLiveOverviewMirrors()
                    self.pruneOrphanedTabSnapshots()
                }
            } else if !self.tabOverviewView.isTransitioning {
                if self.pendingActiveCardFrameRefresh {
                    self.pendingActiveCardFrameRefresh = false
                    self.refreshActiveOverviewCardFrame()
                }
                // Defer by one runloop tick so the final displayLink frame commits immediately.
                DispatchQueue.main.async { [weak self] in
                    guard let self, self.tabOverviewView.isPresented else { return }
                    self.beginLiveOverviewMirrors()
                }
            }
        }

        // Liquid Glass Extensions Coordinator & Popover Callbacks (Free Drag & Drop Across All Toolbar Zones & Button Groups)
        extensionsCoordinator.registerMergedGroup(sidebarCapsule, for: .inSidebarGroup)
        extensionsCoordinator.registerMergedGroup(backForwardCapsule, for: .inBackForwardGroup)
        extensionsCoordinator.registerMergedGroup(rightActionCapsule, for: .inRightActionsGroup)

        extensionsCoordinator.onClickExtension = { [weak self] item, anchor in
            guard let self else { return }
            self.dismissAddressBarPopover()
            // Match macOS system appearance (same as Chromium's `prefers-color-scheme`) so extension HTML text
            // NEVER renders dark text on dark glass when viewing a dark-header website in Light Mode.
            let systemIsDark = NSApp.effectiveAppearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua
            self.extensionPopoverController.toggleExtensionPopup(
                for: item,
                relativeTo: anchor,
                isDark: systemIsDark
            ) { [weak self] width, height, host in
                guard let self else { return nil }
                return self.engine.createExtensionPopupView(
                    forExtensionID: item.id,
                    width: width,
                    height: height,
                    parentView: host,
                    isPrivate: self.isPrivate
                )
            }
        }
        extensionsCoordinator.onEditExtension = { [weak self] item in
            self?.showDescribedExtensionEditor(for: item)
        }
        extensionsCoordinator.onManageExtension = { [weak self] item, anchor in
            self?.showManageExtensionsPopover(relativeTo: anchor, selectingExtensionID: item.id)
        }
        extensionsCoordinator.onRemoveExtension = { [weak self] extID in
            self?.removeExtension(withID: extID)
        }
        extensionsCoordinator.onOpenChromeWebStore = { [weak self] in
            self?.openChromeWebStore()
        }
        extensionsCoordinator.onCustomizeToolbar = { [weak self] in
            self?.toggleCustomizeToolbarSheet()
        }
        extensionsCoordinator.contextMenuProvider = { [weak self] extID in
            self?.engine.extensionContextMenuItems(forExtensionID: extID) ?? []
        }
        extensionsCoordinator.onTriggerContextMenuItem = { [weak self] extID, menuItemID in
            guard let self else { return }
            self.engine.triggerExtensionContextMenuItem(
                itemID: menuItemID,
                forExtensionID: extID,
                pageURL: self.activeTab?.currentURL
            )
        }
        extensionsCoordinator.onDragWillBegin = { [weak self] in
            self?.dismissAddressBarPopover()
            self?.extensionPopoverController.close()
        }

        customizeToolbarSheet.toolbarRectInWindowProvider = { [weak self] in
            guard let self else { return .zero }
            return self.toolbarBarView.convert(self.toolbarBarView.bounds, to: nil)
        }
        customizeToolbarSheet.onToggleNativeItem = { [weak self] id, visible in
            guard let self else { return }
            self.toolbarCustomizationStore.setVisible(visible, for: id)
            self.applyToolbarCustomization(animated: true)
        }
        customizeToolbarSheet.onDropNativeItem = { [weak self] id, ptInWindow in
            self?.handleDropNativeToolbarItem(id, atWindowPoint: ptInWindow)
        }
        customizeToolbarSheet.onPreviewNativeDrop = { [weak self] id, ptInWindow in
            self?.previewNativeSheetDrop(id, atWindowPoint: ptInWindow)
        }
        customizeToolbarSheet.onPreviewExtensionDrop = { [weak self] _, ptInWindow in
            self?.extensionsCoordinator.previewSheetDrop(atWindowPoint: ptInWindow)
        }
        customizeToolbarSheet.onToggleExtension = { [weak self] ext, visible in
            guard let self else { return }
            self.extensionsCoordinator.setHiddenFromToolbar(!visible, forExtensionID: ext.id)
            if self.customizeToolbarSheet.isPresented {
                self.setToolbarCustomizeWobble(true)
            }
        }
        customizeToolbarSheet.onDropExtension = { [weak self] ext, ptInWindow in
            guard let self else { return }
            self.extensionsCoordinator.placeExtensionFromSheet(ext, atWindowPoint: ptInWindow)
            if self.customizeToolbarSheet.isPresented {
                self.setToolbarCustomizeWobble(true)
            }
        }
        customizeToolbarSheet.onResetDefaultSet = { [weak self] in
            guard let self else { return }
            self.toolbarCustomizationStore.resetToDefaults()
            self.extensionsCoordinator.resetLayoutToDefault()
            self.applyToolbarCustomization(animated: true)
        }
        customizeToolbarSheet.onDismiss = { [weak self] in
            self?.cancelNativeToolbarDrag()
            self?.setToolbarCustomizeWobble(false)
            self?.applyToolbarCustomization(animated: true, refreshSheet: false)
        }
        extensionsCoordinator.onToolbarItemsDidChange = { [weak self] in
            guard let self, self.customizeToolbarSheet.isPresented else { return }
            let installed = self.visibleExtensionsForWindow(self.engine.installedExtensions(for: self.activeTab))
            let hiddenIDs = Set(installed.map(\.id).filter { self.extensionsCoordinator.isHiddenFromToolbar($0) })
            self.customizeToolbarSheet.refreshState(
                extensions: installed,
                hiddenExtensionIDs: hiddenIDs,
                isDark: self.chromeController.currentTheme.prefersLightInk
            )
            self.setToolbarCustomizeWobble(true)
        }
        toolbarCustomizationObserver = NotificationCenter.default.addObserver(
            forName: ToolbarCustomizationStore.didChangeNotification,
            object: toolbarCustomizationStore,
            queue: .main
        ) { [weak self] _ in
            self?.applyToolbarCustomization(animated: true)
        }
        applyToolbarCustomization(animated: false)
        extensionsCoordinator.onLayoutNeedsUpdate = { [weak self] animated in
            self?.updateToolbarExtensionConstraints(animated: animated)
        }
        extensionsCoordinator.landmarkProvider = { [weak self] in
            guard let self else {
                let dummy = NSView()
                return ToolbarExtensionLandmarks(
                    toolbarView: dummy,
                    overlayHostView: dummy,
                    sidebarView: dummy,
                    backForwardView: dummy,
                    addressBarView: dummy,
                    rightActionsView: dummy
                )
            }
            // Zone hit-testing assumes sidebar / back-forward sit left of the address bar; once the user moves them
            // behind it they are replaced by hidden stand-ins so extension drags keep resolving sensibly.
            let store = self.toolbarCustomizationStore
            let hiddenStandIn = NSView()
            hiddenStandIn.isHidden = true
            return ToolbarExtensionLandmarks(
                toolbarView: self.toolbarBarView,
                overlayHostView: self.rootView,
                sidebarView: store.clusterSide(.sidebar) == .left ? self.sidebarCluster : hiddenStandIn,
                backForwardView: store.clusterSide(.backForward) == .left ? self.backForwardCluster : hiddenStandIn,
                addressBarView: self.tabAddressBar,
                rightActionsView: self.rightGlassContainer
            )
        }

        extensionPopoverController.onCloseExtensionPopup = { [weak self] extID in
            self?.engine.closeExtensionPopupView(forExtensionID: extID)
        }
        extensionPopoverController.onLoadUnpackedRequested = { [weak self] in
            self?.promptLoadUnpackedExtension()
        }
        extensionPopoverController.onInstallCRXRequested = { [weak self] in
            self?.promptInstallCRXExtension()
        }
        extensionPopoverController.onOpenChromeWebStore = { [weak self] in
            self?.openChromeWebStore()
        }
        extensionPopoverController.onRemoveExtension = { [weak self] extID in
            self?.removeExtension(withID: extID)
        }
        extensionPopoverController.onToggleToolbarPin = { [weak self] extID, showInToolbar in
            self?.extensionsCoordinator.setHiddenFromToolbar(!showInToolbar, forExtensionID: extID)
        }

        extensionsObserver = NotificationCenter.default.addObserver(
            forName: .safariumExtensionsDidUpdate,
            object: engine,
            queue: .main
        ) { [weak self] _ in
            guard let self else { return }
            self.scheduleCoalescedExtensionsRefresh(self.engine.installedExtensions(for: self.activeTab))
        }
        refreshExtensionsUI(engine.installedExtensions(for: activeTab), animated: false)

        settingsObserver = NotificationCenter.default.addObserver(
            forName: .safariumSettingsDidChange,
            object: nil,
            queue: .main
        ) { [weak self] note in
            guard let self else { return }
            let key = note.userInfo?["key"] as? String ?? ""
            if key == BrowserSettings.Key.showFavoritesBar {
                self.updateSeparateTabStripVisibility(animated: true)
            } else if key == BrowserSettings.Key.showFullAddress || key == BrowserSettings.Key.alwaysShowTabTitles {
                self.refreshToolbarUI()
            } else if key == BrowserSettings.Key.refractiveGlassToolbar || key == BrowserSettings.Key.refractiveGlassFrost || key == BrowserSettings.Key.disableToolbarGlassHDR {
                if key == BrowserSettings.Key.refractiveGlassToolbar {
                    for tab in self.tabs { self.syncPageTopInset(for: tab) }
                }
                let stripH = self.glassChromeRowsHeight
                self.toolbarFrostHeightConstraint?.constant = ToolbarGlassView.activeTotalHeight + stripH
                self.webViewportScrollerTopConstraint?.constant = self.webPageTopInset
                self.updateVerticalTabRailVisibility(animated: false)
                self.syncAndRedrawTabsAfterLayoutChange()
                let previous = self.chromeController.currentTheme
                self.chromeController.apply(sample: TopEdgeColorSample(color: previous.sampledColor), animated: true, isStartPage: self.activeTab?.isStartPage == true)
                if previous == self.chromeController.currentTheme {
                    self.applyAdaptiveTheme(previous, animated: key != BrowserSettings.Key.refractiveGlassFrost && key != BrowserSettings.Key.disableToolbarGlassHDR)
                }

            } else if key == BrowserSettings.Key.tabLayout {
                self.applyTabLayoutPreference(animated: true)
            } else if key == BrowserSettings.Key.autoCloseTabs {
                self.pruneExpiredInactiveTabs()
            } else if key == BrowserSettings.Key.touchIDLockedPrivate && !BrowserSettings.shared.requireTouchIDForPrivate {
                self.privateAutoLockTimer?.invalidate()
                self.privateAutoLockTimer = nil
                self.privateResignTime = nil
                self.unlockPrivateWindow(animated: true)
            } else if key == BrowserSettings.Key.preventTracking {
                for tab in self.tabs {
                    let rawHost = tab.currentURL?.isWebURL == true ? (tab.currentURL?.host ?? "") : ""
                    let cleanHost = rawHost.isEmpty ? "" : PrivacyDomainClassifier.sanitizeHostForStorage(rawHost)
                    let effective = self.effectiveProtectionsEnabled(forHost: cleanHost)
                    PrivacyReportStore.shared.updateProtectionsEnabled(effective, forTabID: tab.tabID, isPrivate: self.isPrivate)
                }
                self.refreshPrivacyShieldUI()
            } else if key == BrowserSettings.Key.httpsOnlyMode {
                self.refreshPrivacyShieldUI()
            }
        }

        separateTabStripView.onSelectTab = { [weak self] id in
            guard let self, let idx = self.tabs.firstIndex(where: { $0.tabID == id }) else { return }
            self.tabHoverPreviewController.dismiss(animated: false)
            self.selectTab(at: idx)
        }
        separateTabStripView.onModifyTabSelection = { [weak self] id, modifiers in
            self?.tabHoverPreviewController.dismiss(animated: false)
            self?.handleModifyTabSelection(tabID: id, modifiers: modifiers)
        }
        separateTabStripView.onCloseTab = { [weak self] id in
            guard let self, self.tabs.count > 1, let idx = self.tabs.firstIndex(where: { $0.tabID == id }) else { return }
            self.tabHoverPreviewController.dismiss(animated: false)
            self.closeTab(at: idx)
        }
        separateTabStripView.onReorderTabs = { [weak self] orderedIDs in
            self?.reorderTabs(matchingOrder: orderedIDs)
        }
        separateTabStripView.canTearOffSingleTab = { true }
        separateTabStripView.onBeginTabTearOff = { [weak self] tabID, pillRectInScreen, cursorOffsetInPill, mouseScreen in
            self?.tabHoverPreviewController.dismiss(animated: false)
            self?.beginTabTearOff(
                tabID: tabID,
                pillRectInScreen: pillRectInScreen,
                cursorOffsetInPill: cursorOffsetInPill,
                mouseScreen: mouseScreen
            )
        }
        separateTabStripView.onTabHoverChanged = { [weak self] id, anchorView, hovered in
            self?.handleTabHoverPreview(tabID: id, anchorView: anchorView, hovered: hovered, isVertical: false)
        }
        separateTabStripView.onDropURL = { [weak self] url, targetTabID, openInNewTab in
            guard let self else { return }
            self.openURL(
                url,
                inTabID: targetTabID,
                newTab: openInNewTab,
                activateNewTab: BrowserSettings.shared.activateNewTabsOnOpen
            )
        }
        separateTabStripView.onTabAnimationBegan = { [weak self] in
            self?.tabAddressBar.beginExternalAnimation()
        }
        separateTabStripView.onTabAnimationEnded = { [weak self] in
            self?.tabAddressBar.endExternalAnimation()
        }
        verticalTabRailView.onSelectTab = { [weak self] id in
            guard let self, let idx = self.tabs.firstIndex(where: { $0.tabID == id }) else { return }
            self.tabHoverPreviewController.dismiss(animated: false)
            self.selectTab(at: idx)
        }
        verticalTabRailView.onModifyTabSelection = { [weak self] id, modifiers in
            self?.tabHoverPreviewController.dismiss(animated: false)
            self?.handleModifyTabSelection(tabID: id, modifiers: modifiers)
        }
        verticalTabRailView.onCloseTab = { [weak self] id in
            guard let self, self.tabs.count > 1, let idx = self.tabs.firstIndex(where: { $0.tabID == id }) else { return }
            self.tabHoverPreviewController.dismiss(animated: false)
            self.closeTab(at: idx)
        }
        verticalTabRailView.onReorderTabs = { [weak self] orderedIDs in
            self?.reorderTabs(matchingOrder: orderedIDs)
        }
        verticalTabRailView.canTearOffSingleTab = { true }
        verticalTabRailView.onBeginTabTearOff = { [weak self] tabID, pillRectInScreen, cursorOffsetInPill, mouseScreen in
            self?.tabHoverPreviewController.dismiss(animated: false)
            self?.beginTabTearOff(
                tabID: tabID,
                pillRectInScreen: pillRectInScreen,
                cursorOffsetInPill: cursorOffsetInPill,
                mouseScreen: mouseScreen
            )
        }
        verticalTabRailView.onDropURL = { [weak self] url, targetTabID, openInNewTab in
            guard let self else { return }
            self.openURL(
                url,
                inTabID: targetTabID,
                newTab: openInNewTab,
                activateNewTab: BrowserSettings.shared.activateNewTabsOnOpen
            )
        }
        verticalTabRailView.onTabHoverChanged = { [weak self] id, anchorView, hovered in
            self?.handleTabHoverPreview(tabID: id, anchorView: anchorView, hovered: hovered, isVertical: true)
        }
        privateLockOverlay.onUnlockRequested = { [weak self] in
            self?.authenticateAndUnlockPrivateWindow()
        }
        installPrivateLockObservers()

        findBarView.onSearchChanged = { [weak self] query in
            guard let self, let tab = self.activeTab, !tab.isStartPage else { return }
            if query.isEmpty {
                tab.stopFinding(clearSelection: true)
            } else {
                tab.findText(query, forward: true, matchCase: false, findNext: false)
            }
        }
        findBarView.onFindNext = { [weak self] in
            self?.findNextMatch()
        }
        findBarView.onFindPrevious = { [weak self] in
            self?.findPreviousMatch()
        }
        findBarView.onDismiss = { [weak self] in
            self?.hideFindBar()
        }

        autoCloseTimer = Timer.scheduledTimer(withTimeInterval: 300.0, repeats: true) { [weak self] _ in
            self?.pruneExpiredInactiveTabs()
        }

        websitePolicyObserver = NotificationCenter.default.addObserver(
            forName: .safariumWebsitePoliciesDidChange,
            object: nil,
            queue: .main
        ) { [weak self] note in
            guard let self else { return }
            let cat = note.userInfo?["category"] as? String
            if cat == nil || cat == "Page Zoom" {
                self.applySavedZoomPolicyToOpenTabs()
            }
            if cat == nil || cat == "Content Blockers" {
                for tab in self.tabs {
                    guard let url = tab.currentURL, url.isWebURL, let host = url.host, !host.isEmpty else { continue }
                    let cleanHost = PrivacyDomainClassifier.sanitizeHostForStorage(host)
                    let enabled = self.effectiveProtectionsEnabled(forHost: cleanHost)
                    PrivacyReportStore.shared.updateProtectionsEnabled(enabled, forTabID: tab.tabID, isPrivate: self.isPrivate)
                }
                self.refreshPrivacyShieldUI()
            }
        }
    }

    private func installEventMonitors() {
        // 1. Track last click origin for Download fly-in + Command+Drag extension reordering (before NSThemeFrame/WindowServer!)
        //    + click outside ANYWHERE unfocuses address bar immediately (including live Chromium webview, Start Page, sidebar, toolbar)
        mouseDownMonitor = NSEvent.addLocalMonitorForEvents(matching: [.leftMouseDown, .leftMouseDragged, .leftMouseUp, .rightMouseDown, .flagsChanged, .mouseMoved]) { [weak self] event in
            guard let self, let win = self.window else { return event }
            if self.isPrivateWindowLocked, event.window === win { return event }

            // Dynamically suppress WindowServer's native titlebar drag hijack while hovering over
            // any extensions capsule, the tab track, or while Command is held in the active Safarium window.
            if event.type == .flagsChanged || event.type == .mouseMoved {
                guard event.window === win else { return event }
                if !self.extensionsCoordinator.isDragSessionActive && !self.isAnyTabDragActive && self.nativeToolbarDrag == nil {
                    let cmdDown = event.modifierFlags.contains(.command)
                    let winPt = event.locationInWindow
                    let overExt = self.extensionsCoordinator.containsWindowPoint(winPt)
                    let overTabs = self.isPointInAnyTabTrack(winPt)
                    let isCustomizing = self.customizeToolbarSheet.isPresented
                    let shouldBeMovable = !(isCustomizing || cmdDown || overExt || overTabs)
                    if win.isMovable != shouldBeMovable {
                        win.isMovable = shouldBeMovable
                    }
                }
                return event
            }

            guard event.window === win else { return event }

            if event.type == .leftMouseDragged {
                if self.nativeToolbarDrag != nil {
                    self.continueNativeToolbarDrag(event)
                    return nil
                }
                if self.extensionsCoordinator.isDragSessionActive {
                    self.extensionsCoordinator.continueDrag(event)
                    return nil
                }
                return event
            }
            if event.type == .leftMouseUp {
                if self.nativeToolbarDrag != nil {
                    self.endNativeToolbarDrag(event)
                    win.isMovable = !self.customizeToolbarSheet.isPresented
                    return nil
                }
                if self.extensionsCoordinator.isDragSessionActive {
                    self.extensionsCoordinator.endDrag(event)
                    let cmdDown = event.modifierFlags.contains(.command)
                    let overExt = self.extensionsCoordinator.containsWindowPoint(event.locationInWindow)
                    let overTabs = self.isPointInAnyTabTrack(event.locationInWindow)
                    win.isMovable = !(self.customizeToolbarSheet.isPresented || cmdDown || overExt || overTabs)
                    return nil
                }
                if !self.isAnyTabDragActive {
                    let cmdDown = event.modifierFlags.contains(.command)
                    let overExt = self.extensionsCoordinator.containsWindowPoint(event.locationInWindow)
                    let overTabs = self.isPointInAnyTabTrack(event.locationInWindow)
                    win.isMovable = !(self.customizeToolbarSheet.isPresented || cmdDown || overExt || overTabs)
                }
                return event
            }

            if event.type == .leftMouseDown {
                self.lastMouseDownInWindow = event.locationInWindow
                // A click on the page may navigate: refresh its Back/Forward snapshot while it still shows.
                if let frameView = win.contentView?.superview,
                   let hit = frameView.hitTest(event.locationInWindow),
                   NSStringFromClass(type(of: hit)).contains("RenderWidgetHostView") {
                    self.activeTab?.refreshSnapshotForPointerDown()
                }
                // Toolbar items move only with ⌘ held (as in Safari) or while Customize Toolbar is open; a plain
                // click on an extension goes to the icon itself.
                let canRearrange = event.modifierFlags.contains(.command) || self.customizeToolbarSheet.isPresented
                if canRearrange && self.extensionsCoordinator.beginDragIfHit(event) {
                    win.isMovable = false
                    return nil
                }
                if self.customizeToolbarSheet.isPresented && self.beginNativeToolbarDragIfHit(event) {
                    win.isMovable = false
                    return nil
                }
                let overTabs = self.isPointInAnyTabTrack(event.locationInWindow)
                if overTabs || self.customizeToolbarSheet.isPresented {
                    win.isMovable = false
                } else if !win.isMovable && !event.modifierFlags.contains(.command) {
                    win.isMovable = true
                }
            }
            if self.tabAddressBar.isAddressBarEditing {
                let anchor = self.tabAddressBar.activePillAnchorView
                let ptInPill = anchor.convert(event.locationInWindow, from: nil)
                if !anchor.bounds.contains(ptInPill) {
                    self.tabAddressBar.endAddressEditing(restoreURL: true)
                    self.dismissAddressBarPopover()
                    win.makeFirstResponder(nil)
                }
            }
            return event
        }

        // 2. Middle-click (`buttonNumber == 2`) on ANY tab slot or Tab Overview card closes that tab (disabled when only 1 tab is open).
        middleClickMonitor = NSEvent.addLocalMonitorForEvents(matching: [.otherMouseDown, .otherMouseUp]) { [weak self] event in
            guard let self, event.window === self.window, event.buttonNumber == 2, !self.isPrivateWindowLocked else { return event }
            let inOverview = self.tabOverviewView.isPresented
            if inOverview, self.tabOverviewView.isTransitioning {
                self.middleClickPressedTabID = nil
                return nil
            }
            if event.type == .otherMouseDown {
                let hitID = inOverview
                    ? self.tabOverviewView.tabId(atWindowPoint: event.locationInWindow)
                    : self.tabIDAtWindowPoint(event.locationInWindow)
                guard let hitID else {
                    self.middleClickPressedTabID = nil
                    return inOverview ? nil : event
                }
                if self.tabs.count <= 1 {
                    self.middleClickPressedTabID = nil
                    return nil
                }
                self.middleClickPressedTabID = hitID
                return nil
            }
            if event.type == .otherMouseUp {
                let pressedID = self.middleClickPressedTabID
                self.middleClickPressedTabID = nil
                let releaseID = inOverview
                    ? self.tabOverviewView.tabId(atWindowPoint: event.locationInWindow)
                    : self.tabIDAtWindowPoint(event.locationInWindow)
                if let pressedID,
                   self.tabs.count > 1,
                   releaseID == pressedID {
                    if inOverview {
                        self.tabOverviewView.onCloseTab?(pressedID)
                        return nil
                    } else if let idx = self.tabs.firstIndex(where: { $0.tabID == pressedID }) {
                        self.closeTab(at: idx)
                        return nil
                    }
                }
                if inOverview { return nil }
            }
            return event
        }

        // 2b. Native macOS right-click on toolbar background / native toolbar buttons -> "Customize Toolbar…"
        rightClickMonitor = NSEvent.addLocalMonitorForEvents(matching: .rightMouseDown) { [weak self] event in
            guard let self, event.window === self.window, !self.isPrivateWindowLocked else { return event }
            let ptInToolbar = self.toolbarBarView.convert(event.locationInWindow, from: nil)
            guard self.toolbarBarView.bounds.contains(ptInToolbar) else { return event }

            // Let extension icon buttons open their own rich context menu (<Extension Name> > + Manage + Customize)
            if self.extensionsCoordinator.containsWindowPoint(event.locationInWindow) {
                return event
            }
            // Let address bar text field open standard Cut/Copy/Paste when editing
            if self.window?.firstResponder is NSTextView {
                let ptInAddr = self.tabAddressBar.convert(event.locationInWindow, from: nil)
                if self.tabAddressBar.bounds.contains(ptInAddr) {
                    return event
                }
            }

            // Native Safari tab right-click menu when clicking on any tab pill (active or inactive)
            if let hitTabID = self.tabAddressBar.tabID(atWindowPoint: event.locationInWindow),
               let tabIdx = self.tabs.firstIndex(where: { $0.tabID == hitTabID }) {
                let menu = self.buildTabContextMenu(forTabAt: tabIdx)
                NSMenu.popUpContextMenu(menu, with: event, for: self.tabAddressBar)
                return nil
            }

            // Native Safari Back/Forward history menu on right-click over `<` or `>`
            if !self.backForwardCluster.isHidden,
               let hit = self.backForwardCapsule.hitNativeButton(atWindowPoint: event.locationInWindow),
               (hit.id == "back" || hit.id == "forward") {
                let dir: SwipeNavigationController.Direction = (hit.id == "back") ? .back : .forward
                if let historyMenu = self.buildBackForwardHistoryMenu(direction: dir) {
                    self.backForwardCapsule.presentMenu(historyMenu, anchoredToButton: hit.id)
                    return nil
                }
            }

            let menu = NSMenu(title: "Toolbar")
            let customizeItem = NSMenuItem(
                title: "Customize Toolbar…",
                action: #selector(self.menuCustomizeToolbarAction),
                keyEquivalent: ""
            )
            customizeItem.target = self
            customizeItem.image = AssetLoader.shared.symbol(named: "wrench.adjustable", pointSize: 13.0, weight: .regular)
            menu.addItem(customizeItem)
            NSMenu.popUpContextMenu(menu, with: event, for: self.toolbarBarView)
            return nil
        }

        // 3. Full keyboard navigation: Tab Overview arrows/Return/Delete/Esc, Ctrl+Tab / Ctrl+Shift+Tab,
        //    Cmd+Opt+Left/Right tab cycling, Cmd+Left/Right Back/Forward, Cmd+= Zoom In, Esc dismissal,
        //    and Start Page Space/Arrow/PageUp/PageDown/Home/End scrolling.
        keyDownMonitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
            guard let self, let win = self.window else { return event }
            let isSameOrChildWindow = (event.window === win)
                || (event.window == nil && win.isKeyWindow)
                || (win.childWindows?.contains(where: { $0 === event.window }) == true)
            guard isSameOrChildWindow else { return event }
            if self.isPrivateWindowLocked {
                return self.filterKeyDownWhilePrivateLocked(event)
            }
            // Strip `.numericPad` & `.function` (always set on macOS arrow/page/home/end keys!)
            let primaryMods = event.modifierFlags.intersection([.command, .shift, .option, .control])
            let isEditingAppKitText = (win.firstResponder is NSTextView)
            let frClassName = win.firstResponder.map { NSStringFromClass(type(of: $0)) } ?? ""
            let frView = win.firstResponder as? NSView
            let isWebViewFocused = frClassName.contains("RenderWidgetHostView")
                && (self.activeTab.map { frView?.isDescendant(of: $0.contentView) == true } ?? false)

            if self.tabOverviewView.isPresented && !self.tabAddressBar.isCurrentlyEditingAddress {
                if self.tabOverviewView.handleKeyDown(event) {
                    return nil
                }
            }

            if event.keyCode == 53, primaryMods.isEmpty { // Escape
                if self.selectedTabIDs.count > 1 {
                    self.clearMultiTabSelection()
                    return nil
                }
                let hasOverlay = self.isDistractionControlActive
                    || self.customizeToolbarSheet.isPresented
                    || !self.findBarView.isHidden
                    || self.pageMenuPopover.isShown
                    || self.addressBarPopover.isShown
                    || self.tabOverviewView.isPresented
                    || self.extensionsCoordinator.isDragSessionActive
                if hasOverlay {
                    self.handleEscapeOrStop()
                    return nil
                }
            }

            // Ctrl+Tab / Ctrl+Shift+Tab -> Next / Previous Tab
            if event.keyCode == 48 {
                if primaryMods == .control {
                    self.cycleNextTab()
                    return nil
                } else if primaryMods == [.control, .shift] {
                    self.cyclePreviousTab()
                    return nil
                }
            }

            // Cmd+Opt+Left / Cmd+Opt+Right -> Previous / Next Tab (standard macOS Safari)
            if primaryMods == [.command, .option] {
                if event.keyCode == 123 { // Left arrow
                    self.cyclePreviousTab()
                    return nil
                } else if event.keyCode == 124 { // Right arrow
                    self.cycleNextTab()
                    return nil
                }
            }

            // Keyboard Zoom shortcuts (layout-aware for non-US Q layouts + US + Numpad):
            // - Non-US Q layouts: `-` (kc=24) zooms OUT, `*`/`?` (kc=27) zooms IN, `Shift+4` (`+`) / `Shift+0` (`=`) zoom IN
            // - US / ISO: `-` (kc=27) zooms OUT, `=`/`+` (kc=24) zooms IN
            // - Numpad: `+` (kc=69) zooms IN, `-` (kc=78) zooms OUT, `0` (kc=82) resets zoom
            if primaryMods == .command || primaryMods == [.command, .shift] {
                let ch = event.characters ?? ""
                let chIgn = event.charactersIgnoringModifiers ?? ""

                let isZoomOut = (ch == "-" || chIgn == "-" || ch == "_" || event.keyCode == 78)
                let isAltLayoutQuestionZoomIn = (event.keyCode == 27 && (ch == "*" || ch == "?" || chIgn == "*" || chIgn == "?"))
                let isZoomIn = (ch == "+" || ch == "=" || chIgn == "+" || chIgn == "=" || event.keyCode == 69 || isAltLayoutQuestionZoomIn)

                if isZoomOut {
                    self.zoomOutActiveTab()
                    return nil
                }
                if isZoomIn {
                    self.zoomInActiveTab()
                    return nil
                }
                if primaryMods == .command && (chIgn == "0" || event.keyCode == 82) {
                    self.resetZoomActiveTab()
                    return nil
                }
            }

            if self.handleWindowKeyEquivalent(event) {
                return nil
            }

            // Cmd+Shift+[ / Cmd+Shift+] (also `{` / `}` on US, other layouts' keys at kc=33/30) -> Prev / Next Tab
            if primaryMods == [.command, .shift] {
                let ch = event.characters ?? ""
                let chIgn = event.charactersIgnoringModifiers ?? ""
                if ch == "{" || chIgn == "[" || event.keyCode == 33 {
                    self.cyclePreviousTab()
                    return nil
                }
                if ch == "}" || chIgn == "]" || event.keyCode == 30 {
                    self.cycleNextTab()
                    return nil
                }
            }

            // F5 / Cmd+F5 -> Reload / Hard Reload, F12 -> Web Inspector (universal browser shortcuts)
            if event.keyCode == 96 { // F5
                if primaryMods == .command || primaryMods == .shift {
                    self.reloadActiveTabIgnoringCache()
                    return nil
                } else if primaryMods.isEmpty {
                    self.reloadActiveTab()
                    return nil
                }
            }
            if event.keyCode == 111 && primaryMods.isEmpty { // F12
                self.showDevToolsForActiveTab()
                return nil
            }

            // Cmd+Opt+J (Chrome Console) / Cmd+Shift+C (Inspect Element) -> Web Inspector
            if primaryMods == [.command, .option],
               (event.charactersIgnoringModifiers?.lowercased() == "j") {
                self.showDevToolsForActiveTab()
                return nil
            }
            if primaryMods == [.command, .shift],
               (event.charactersIgnoringModifiers?.lowercased() == "j") {
                self.toggleDownloadsPopover()
                return nil
            }

            // Cmd+Left / Cmd+Right -> History Back / Forward
            // When Chromium's web view is focused, SXBrowserClient::OnPreKeyEvent handles Cmd+Left/Right
            // so editable webpage inputs still jump to line start/end while non-editable pages navigate.
            // When Start Page, Error Page, or non-text AppKit views are focused, handle immediately here.
            if primaryMods == .command && (event.keyCode == 123 || event.keyCode == 124) {
                if !isEditingAppKitText && !isWebViewFocused {
                    if event.keyCode == 123 {
                        self.navigateBackInActiveTab()
                    } else {
                        self.navigateForwardInActiveTab()
                    }
                    return nil
                }
                return event
            }

            // Native Start Page keyboard scrolling (Space, Shift+Space, Up/Down, PageUp/PageDown, Home/End, Cmd+Up/Down)
            if let tab = self.activeTab, tab.isStartPage,
               !self.tabOverviewView.isPresented,
               !self.addressBarPopover.isShown,
               !isEditingAppKitText {
                if event.keyCode == 49 && (primaryMods.isEmpty || primaryMods == .shift) { // Space / Shift+Space
                    let dir = primaryMods == .shift ? 1 : -1
                    if event.isARepeat && !self.startPageView.canScrollVertically(direction: dir) {
                        return nil
                    }
                    self.spaceGlideTargetFraction = nil
                    self.elasticScrollEngine.triggerSpaceScroll(direction: dir, isRepeat: event.isARepeat, isStartPage: true)
                    return nil
                }
                if primaryMods.isEmpty {
                    switch event.keyCode {
                    case 126: // Up arrow
                        if event.isARepeat && !self.startPageView.canScrollVertically(direction: 1) {
                            return nil
                        }
                        self.spaceGlideTargetFraction = nil
                        self.elasticScrollEngine.triggerSpaceScroll(direction: 1, isRepeat: event.isARepeat, isStartPage: true, isLine: true)
                        return nil
                    case 125: // Down arrow
                        if event.isARepeat && !self.startPageView.canScrollVertically(direction: -1) {
                            return nil
                        }
                        self.spaceGlideTargetFraction = nil
                        self.elasticScrollEngine.triggerSpaceScroll(direction: -1, isRepeat: event.isARepeat, isStartPage: true, isLine: true)
                        return nil
                    case 116: // Page Up
                        self.startPageView.scrollByDeltaY(max(240, self.startPageView.bounds.height * 0.85))
                        return nil
                    case 121: // Page Down
                        self.startPageView.scrollByDeltaY(-max(240, self.startPageView.bounds.height * 0.85))
                        return nil
                    case 115: // Home
                        self.startPageView.scrollToEdge(top: true)
                        return nil
                    case 119: // End
                        self.startPageView.scrollToEdge(top: false)
                        return nil
                    default:
                        break
                    }
                } else if primaryMods == .command {
                    if event.keyCode == 126 { // Cmd+Up
                        self.startPageView.scrollToEdge(top: true)
                        return nil
                    } else if event.keyCode == 125 { // Cmd+Down
                        self.startPageView.scrollToEdge(top: false)
                        return nil
                    }
                }
            }

            // Webpage Space / Shift+Space and Up/Down Arrow fallback when the window (not Chromium's RenderWidgetHostView
            // or an AppKit text field) currently holds focus (e.g. right after switching tabs or pressing Escape out of the address bar).
            let isSpaceKey = event.keyCode == 49 && (primaryMods.isEmpty || primaryMods == .shift)
            let isVerticalArrowKey = primaryMods.isEmpty && (event.keyCode == 126 || event.keyCode == 125)
            if let tab = self.activeTab, !tab.isNativeInternalPage,
               self.tabLoadErrors[tab.tabID] == nil,
               !isWebViewFocused,
               !isEditingAppKitText,
               !self.tabOverviewView.isPresented,
               !self.addressBarPopover.isShown,
               !self.swipeNavigationController.isTrackingOrAnimating,
               isSpaceKey || isVerticalArrowKey {
                let isLine = isVerticalArrowKey
                let dir: Int = isSpaceKey
                    ? (primaryMods == .shift ? 1 : -1)
                    : (event.keyCode == 126 ? 1 : -1)
                let isRepeat = event.isARepeat
                self.spaceGlideTargetFraction = nil
                if isRepeat {
                    self.syncElasticMetrics(for: tab, isFreshTelemetry: false)
                    self.elasticScrollEngine.triggerSpaceScroll(direction: dir, isRepeat: true, isStartPage: false, isLine: isLine)
                    return nil
                }
                // The cached inner-scroll state belongs to whatever was last under the pointer; on pages whose real
                // scroller is an inner element that made Space/Arrows "stuck" until the user hovered or clicked it. Probe
                // the scroller under the centre (where the glide is delivered) and start once fresh metrics are in.
                self.probeScrollStateAtPageCenter(of: tab)
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.035) { [weak self, weak tab] in
                    guard let self, let tab, tab === self.activeTab else { return }
                    self.syncElasticMetrics(for: tab, isFreshTelemetry: true)
                    self.elasticScrollEngine.triggerSpaceScroll(direction: dir, isRepeat: false, isStartPage: false, isLine: isLine)
                }
                return nil
            }
            return event
        }

        // 4. Native 120fps Pinch-to-Zoom + Page Overshoot + GPU-Camera Pinch-to-Tab-Overview:
        //    Also observes indirect `.gesture` (`NSTouch`) events (without swallowing them) so a premature
        //    `.magnify` `.ended`/`.cancelled` never snaps page or video rubber-band back while 2+ fingers stay down.
        magnifyMonitor = NSEvent.addLocalMonitorForEvents(matching: [.magnify, .smartMagnify, .gesture]) { [weak self] event in
            guard let self, let win = self.window, event.window === win, !self.isPrivateWindowLocked else { return event }
            let useInWindowVideoZoom = self.isHTMLFullscreenActive && self.htmlVideoFullscreenController == nil
            if event.type == .gesture {
                self.pinchCoordinator.handleTouchEvent(event, activeTab: self.activeTab)
                if useInWindowVideoZoom || self.inWindowVideoZoom.isRubberBanding {
                    if useInWindowVideoZoom {
                        self.inWindowVideoZoom.attach(to: self.activeTab)
                    }
                    self.inWindowVideoZoom.handleTouchEvent(event)
                }
                return event
            }
            if useInWindowVideoZoom {
                self.inWindowVideoZoom.attach(to: self.activeTab)
                return self.inWindowVideoZoom.handle(event, in: win) ? nil : event
            }
            if event.type == .smartMagnify {
                if self.pinchCoordinator.isWaitingForPhysicalRelease {
                    self.pinchCoordinator.endPhysicalGestureIfNeeded(activeTab: self.activeTab)
                }
                return event
            }
            if PinchGestureCoordinator.debugPinch {
                fputs("[pinch] monitor ownWindow=\(event.window === self.window) loc=\(event.locationInWindow)\n", stderr)
            }
            if self.elasticScrollEngine.isOverscrolling {
                self.elasticScrollEngine.resetImmediately()
            }
            return self.handleMagnify(event) ? nil : event
        }

        // 4b. Native 120Hz Trackpad Back/Forward Swipe Navigation + Elastic Scrolling & Pull-to-Refresh Engine:
        //     Horizontal two-finger trackpad swipes reveal the previous/next page snapshot underneath;
        //     vertical boundary scrolling drives crisp GPU rubber-band + pull-to-refresh.
        //     Also consume `.swipe` (3-finger trackpad swipe) natively so Chromium never spawns a back/forward arrow overlay.
        scrollWheelMonitor = NSEvent.addLocalMonitorForEvents(matching: [.scrollWheel, .swipe]) { [weak self] event in
            guard let self,
                  let win = self.window,
                  event.window === win,
                  !self.isPrivateWindowLocked,
                  let tab = self.activeTab,
                  !self.tabOverviewView.isPresented,
                  !self.addressBarPopover.isShown else {
                return event
            }
            if self.pinchCoordinator.isWaitingForPhysicalRelease,
               event.type == .scrollWheel,
               (event.phase.contains(.began) || event.phase.contains(.changed)) {
                self.pinchCoordinator.endPhysicalGestureIfNeeded(activeTab: tab)
            }
            guard !self.pinchCoordinator.isActive else {
                return event
            }
            if event.type == .scrollWheel, self.isHTMLFullscreenActive, self.htmlVideoFullscreenController == nil {
                self.inWindowVideoZoom.attach(to: tab)
                if self.inWindowVideoZoom.handle(event, in: win) {
                    return nil
                }
            }
            if event.type == .swipe {
                if event.deltaX > 0 {
                    if tab.canGoBack {
                        self.navigateBackInActiveTab()
                    } else if self.canSwipeBackToClose(tab) {
                        self.closeActiveTab()
                    }
                } else if event.deltaX < 0 && tab.canGoForward {
                    self.navigateForwardInActiveTab()
                }
                return nil
            }
            let ptInStage = self.contentStageView.convert(event.locationInWindow, from: nil)
            let pointerOverStage = self.contentStageView.bounds.contains(ptInStage)
            guard pointerOverStage || self.elasticScrollEngine.isOverscrolling || self.nativePullToRefreshController.isActive || self.swipeNavigationController.isTrackingOrAnimating else {
                return event
            }

            if !self.elasticScrollEngine.isOverscrolling && !self.nativePullToRefreshController.isOwningGesture {
                let wasTrackingSwipe = self.swipeNavigationController.isTrackingOrAnimating
                self.swipeNavigationController.useCompositorOverscrollStart = false
                if self.swipeNavigationController.handleScrollWheel(event) {
                    self.webViewportScrollerView.hideImmediately()
                    // The swipe owns the rest of this gesture, so its ended phase never reaches the scroll bookkeeping
                    // below. Release the hold the touch's mayBegin set: left on, it pauses the page snapshots the next
                    // swipe needs (it then slid in a blank light fill: the "white flash").
                    if self.isTrackpadScrollActive { self.endTrackpadScrollInteraction() }
                    if !wasTrackingSwipe && !tab.isNativeInternalPage && self.tabLoadErrors[tab.tabID] == nil {
                        return Self.scrollEvent(event, withVerticalPointDelta: 0, forceScrollPhase: 8)
                    }
                    return nil
                }
            }

            guard !tab.isNativeInternalPage, self.tabLoadErrors[tab.tabID] == nil else {
                return event
            }
            let phase = event.phase
            let momPhase = event.momentumPhase
            if phase.contains(.mayBegin) || phase.contains(.began) || (phase.isEmpty && momPhase.isEmpty) {
                self.syncElasticMetrics(for: tab, isFreshTelemetry: false)
            }
            if phase.contains(.mayBegin) || phase.contains(.began) {
                let winPt: NSPoint
                if let cgLoc = event.cgEvent?.location, let win = self.window {
                    let screenH = NSScreen.screens.first?.frame.height ?? win.frame.maxY
                    winPt = win.convertPoint(fromScreen: NSPoint(x: cgLoc.x, y: screenH - cgLoc.y))
                } else {
                    winPt = event.locationInWindow
                }
                let ptInTab = tab.contentView.convert(winPt, from: nil)
                let h = tab.contentView.bounds.height
                let topDownY = tab.contentView.isFlipped ? ptInTab.y : (h - ptInTab.y)
                let nativeInset = tab.usesNativeTopContentInset ? self.webPageTopInset : 0.0
                let zoom = max(0.25, CGFloat(tab.pageZoomFactor))
                let cssPt = NSPoint(x: ptInTab.x / zoom, y: (topDownY - nativeInset) / zoom)
                let nowProbe = CACurrentMediaTime()
                let isDuplicateBegan = phase.contains(.began)
                    && (nowProbe - self.lastScrollProbeAt) < 0.06
                    && hypot(cssPt.x - self.lastScrollProbePoint.x, cssPt.y - self.lastScrollProbePoint.y) < 8.0
                if !isDuplicateBegan {
                    self.lastScrollProbeAt = nowProbe
                    self.lastScrollProbePoint = cssPt
                    tab.probeScrollState(atCSSPoint: cssPt)
                }
            }
            let trackpadActive =
                phase.contains(.began) || phase.contains(.changed) || phase.contains(.mayBegin) ||
                momPhase.contains(.began) || momPhase.contains(.changed)
            let momentumEnded = momPhase.contains(.ended) || momPhase.contains(.cancelled)
            let fingersEnded = phase.contains(.ended) || phase.contains(.cancelled)
            let discreteWheel = phase.isEmpty && momPhase.isEmpty && (abs(event.scrollingDeltaY) > 0.05 || abs(event.scrollingDeltaX) > 0.05)
            if trackpadActive || discreteWheel {
                self.scrollIdleWorkItem?.cancel()
                self.scrollIdleWorkItem = nil
                if !self.isTrackpadScrollActive {
                    self.isTrackpadScrollActive = true
                    tab.setScrollInteractionActive(true)
                }
            }
            if !trackpadActive && (momentumEnded || fingersEnded || discreteWheel) {
                // Keep sampling and appearance changes paused across successive
                // wheel ticks as well as the gap between touch and momentum.
                self.scrollIdleWorkItem?.cancel()
                let work = DispatchWorkItem { [weak self] in
                    self?.endTrackpadScrollInteraction()
                }
                self.scrollIdleWorkItem = work
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.18, execute: work)
            }
            let pageBg = tab.pageBackgroundColor
            let effectiveBg = (pageBg?.alphaComponent ?? 0) > 0.5 ? pageBg! : self.defaultWebPrepaintCanvasColor
            let topInset = self.isHTMLFullscreenActive ? 0.0 : self.toolbarStackHeight
            let viewportH = max(320.0, self.contentStageView.bounds.height - topInset)
            let ptrAction = self.nativePullToRefreshController.handleScrollWheel(
                event,
                atTop: tab.scrollY <= 1.0 && !tab.canInnerScrollUp,
                scrollY: tab.scrollY,
                canInnerScrollUp: tab.canInnerScrollUp,
                isReloadableWebPage: !tab.isNativeInternalPage && tab.currentURL?.scheme != "chrome-extension",
                topInset: topInset,
                viewportHeight: viewportH,
                pageBackground: effectiveBg
            )
            // CoreGraphics CGScrollPhase raw values: began=1, cancelled=8; CGMomentumScrollPhase end=3.
            switch ptrAction {
            case .consume:
                return nil
            case .cancelChromiumGesture:
                return Self.scrollEvent(event, withVerticalPointDelta: 0, forceScrollPhase: 8)
            case .cancelChromiumGestureAtTop(let snapToTop):
                if snapToTop {
                    let prevY = tab.scrollY
                    tab.scrollToY(0)
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.03) { [weak self, weak tab] in
                        guard let self, let tab, tab === self.activeTab else { return }
                        if tab.scrollY > 0.5 && tab.scrollY <= prevY + 1.0 && self.nativePullToRefreshController.isActive {
                            tab.scrollToY(0)
                        }
                    }
                }
                return Self.scrollEvent(event, withVerticalPointDelta: 0, forceScrollPhase: 8)
            case .endChromiumMomentumAtTop(let snapToTop):
                if snapToTop {
                    let prevY = tab.scrollY
                    tab.scrollToY(0)
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.03) { [weak self, weak tab] in
                        guard let self, let tab, tab === self.activeTab else { return }
                        if tab.scrollY > 0.5 && tab.scrollY <= prevY + 1.0 && self.nativePullToRefreshController.isActive {
                            tab.scrollToY(0)
                        }
                    }
                }
                return Self.scrollEvent(event, withVerticalPointDelta: 0, forceScrollPhase: 0, forceMomentumPhase: 3)
            case .forwardResidual(let residualDY, let synthesizeBegan):
                return Self.scrollEvent(
                    event,
                    withVerticalPointDelta: residualDY,
                    forceScrollPhase: synthesizeBegan ? 1 : nil
                )
            case .passThrough:
                break
            }
            // Inner-scroller, bottom, and horizontal 120Hz elastic overscroll continue natively in Chromium.
            return event
        }

        // 5. Route extension/engine new-tab requests (e.g., chrome.runtime.openOptionsPage / chrome.tabs.create)
        //    strictly into native Safarium tabs — never raw Chrome windows!
        engineNewTabObserver = NotificationCenter.default.addObserver(
            forName: Notification.Name("SXEngineRuntimeRequestNewTabNotification"),
            object: nil,
            queue: .main
        ) { [weak self] note in
            guard let self else { return }
            let requestedPrivate = (note.userInfo?["isPrivate"] as? Bool)
                ?? (note.userInfo?["isPrivate"] as? NSNumber)?.boolValue
            if let appDel = NSApp.delegate as? AppDelegate {
                if let requestedPrivate {
                    let targetWC: SafariWindowController?
                    if let activeWC = appDel.activeWindowController, activeWC.isPrivate == requestedPrivate {
                        targetWC = activeWC
                    } else {
                        targetWC = appDel.aiWindowControllers.first(where: { $0.isPrivate == requestedPrivate })
                    }
                    if let targetWC {
                        guard targetWC === self else { return }
                    } else if let activeWC = appDel.activeWindowController, activeWC !== self {
                        return
                    }
                } else if let activeWC = appDel.activeWindowController, activeWC !== self {
                    return
                }
            }
            let url: URL? = (note.userInfo?["url"] as? URL)
                ?? (note.userInfo?["url"] as? String).flatMap { URL(string: $0) }
            guard let url, self.admitsOpenRequest(for: url, source: "runtime") else { return }
            self.extensionPopoverController.close()
            self.dismissAddressBarPopover()
            self.createNewTab(url: url, activate: true)
            self.window?.makeKeyAndOrderFront(nil)
        }

        // 5b. Route renderer Space / Shift+Space scrolls into 120Hz touchpad-inertia scrolling
        spaceScrollObserver = NotificationCenter.default.addObserver(
            forName: Notification.Name("SXBrowserTabRequestSpaceScrollNotification"),
            object: nil,
            queue: .main
        ) { [weak self] note in
            // SAFARIUM_SCROLL_DEBUG: also accept Space while the app is in the background (CDP-driven measurements).
            guard let self,
                  let window = self.window, window.isKeyWindow || (ScrollDebugLog.isEnabled && NSApp.keyWindow == nil),
                  let tab = self.activeTab, !tab.isNativeInternalPage,
                  self.tabLoadErrors[tab.tabID] == nil,
                  !self.swipeNavigationController.isTrackingOrAnimating,
                  !self.tabOverviewView.isPresented,
                  !self.addressBarPopover.isShown else { return }
            let dir = (note.userInfo?["direction"] as? NSNumber)?.intValue ?? -1
            let isRepeat = (note.userInfo?["isRepeat"] as? NSNumber)?.boolValue ?? false
            let isLine = (note.userInfo?["isLine"] as? NSNumber)?.boolValue ?? false
            let fx = (note.userInfo?["fractionX"] as? NSNumber)?.doubleValue ?? -1
            let fy = (note.userInfo?["fractionY"] as? NSNumber)?.doubleValue ?? -1
            self.spaceGlideTargetFraction = (0...1).contains(fx) && (0...1).contains(fy) ? CGPoint(x: fx, y: fy) : nil
            let syncFresh = !self.elasticScrollEngine.isAnimatingKeyboardScroll
                && !self.elasticScrollEngine.isAnimatingRubberBand
                && !self.elasticScrollEngine.isOverscrolling
            self.syncElasticMetrics(for: tab, isFreshTelemetry: syncFresh)
            self.elasticScrollEngine.triggerSpaceScroll(direction: dir, isRepeat: isRepeat, isStartPage: false, isLine: isLine)
        }
    }

    private static func tabShortcutDigit(for event: NSEvent) -> Int? {
        if let chIgn = event.charactersIgnoringModifiers, let digit = Int(chIgn), (1...9).contains(digit) {
            return digit
        }
        switch event.keyCode {
        case 18, 83: return 1
        case 19, 84: return 2
        case 20, 85: return 3
        case 21, 86: return 4
        case 23, 87: return 5
        case 22, 88: return 6
        case 26, 89: return 7
        case 28, 91: return 8
        case 25, 92: return 9
        default: return nil
        }
    }

    private func handleWindowKeyEquivalent(_ event: NSEvent) -> Bool {
        guard event.type == .keyDown else { return false }
        let primaryMods = event.modifierFlags.intersection([.command, .shift, .option, .control])
        guard primaryMods == .command else { return false }

        if BrowserSettings.shared.cmdNumberSwitchesTabs, let digit = Self.tabShortcutDigit(for: event) {
            selectTabShortcut(tag: digit - 1)
            return true
        }
        let chIgn = (event.charactersIgnoringModifiers ?? "").lowercased()
        let isCmdS = (chIgn == "s")
            || (event.keyCode == 1 && (chIgn.isEmpty || !chIgn.unicodeScalars.allSatisfy(\.isASCII)))
        if isCmdS {
            saveActiveTab()
            return true
        }
        return false
    }

    private func findRenderWidgetHostView(in root: NSView) -> NSView? {
        for sub in root.subviews {
            let name = NSStringFromClass(type(of: sub))
            if name.contains("RenderWidgetHostView") {
                return sub
            }
            if let nested = findRenderWidgetHostView(in: sub) {
                return nested
            }
        }
        return nil
    }

    /// Sub-point travel not yet sent: wheel point deltas are whole points, so each frame sends the rounded running
    /// total and keeps the rest (no per-frame rounding error, no drift, even pacing at low speed).
    private var syntheticScrollRemainder: CGFloat = 0.0

    /// Delivers one frame of the Space momentum glide. Web pages get a real momentum-phase scroll stream
    /// (began / changed / ended) sent straight to the page's view, so Chromium latches one scroller for the whole
    /// glide and ends it exactly when the glide ends; the start page scrolls natively.
    /// Asks the renderer for the inner-scroll state at the centre of the page (CSS px), where Space glides land.
    private func probeScrollStateAtPageCenter(of tab: BrowserTabEngine) {
        let host = tab.contentView
        let nativeInset = tab.usesNativeTopContentInset ? webPageTopInset : 0.0
        let zoom = max(0.25, CGFloat(tab.pageZoomFactor))
        let visibleHeight = max(0.0, host.bounds.height - nativeInset)
        let center = NSPoint(x: host.bounds.midX / zoom, y: (visibleHeight * 0.5) / zoom)
        tab.probeScrollState(atCSSPoint: center)
    }

    private func dispatchSyntheticMomentumScroll(_ deltaY: CGFloat, phase: ElasticScrollEngine.SyntheticScrollPhase) {
        guard let tab = activeTab else { return }
        if tab.isStartPage {
            if deltaY != 0.0 { startPageView.scrollByDeltaY(deltaY) }
            return
        }
        guard let window else { return }
        if phase == .began { syntheticScrollRemainder = 0.0 }
        let runningTotal = syntheticScrollRemainder + deltaY
        let wholePoints = runningTotal.rounded()
        syntheticScrollRemainder = (phase == .ended) ? 0.0 : (runningTotal - wholePoints)
        // Nothing to move this frame: keep the stream quiet (no zero-delta "changed" events).
        if phase == .changed && abs(wholePoints) < 0.5 { return }

        let targetView = findRenderWidgetHostView(in: tab.contentView) ?? tab.contentView
        // Chromium ignores a momentum stream that no gesture opened, so open it like a real trackpad flick:
        // fingers down (began) and lifted (ended) with no travel, then the momentum phase carries the glide.
        if phase == .began {
            sendSyntheticScrollEvent(points: 0, scrollPhase: 1, momentumPhase: 0, to: targetView, in: window)
            sendSyntheticScrollEvent(points: 0, scrollPhase: 4, momentumPhase: 0, to: targetView, in: window)
        }
        let momentum: Int64
        switch phase {
        case .began: momentum = 1      // kCGMomentumScrollPhaseBegin
        case .changed: momentum = 2    // kCGMomentumScrollPhaseContinue
        case .ended: momentum = 3      // kCGMomentumScrollPhaseEnd
        }
        sendSyntheticScrollEvent(points: wholePoints, scrollPhase: 0, momentumPhase: momentum, to: targetView, in: window)
    }

    private func sendSyntheticScrollEvent(points: CGFloat, scrollPhase: Int64, momentumPhase: Int64,
                                          to targetView: NSView, in window: NSWindow) {
        let intPoints = Int64(points.rounded())
        guard let cg = CGEvent(scrollWheelEvent2Source: nil, units: .pixel, wheelCount: 1,
                               wheel1: Int32(clamping: intPoints), wheel2: 0, wheel3: 0) else { return }
        // Keyboard Space / Shift+Space scrolls the page itself (never an unrelated sidebar under an idle cursor).
        let b = webContentHost.bounds
        var local = NSPoint(x: b.midX, y: b.midY)
        if let f = spaceGlideTargetFraction {
            local.x = b.minX + f.x * b.width
            local.y = webContentHost.isFlipped ? b.minY + f.y * b.height : b.maxY - f.y * b.height
        }
        let pointInWindow = webContentHost.convert(local, to: nil)
        let screenPoint = window.convertPoint(toScreen: pointInWindow)
        let primaryH = NSScreen.screens.first?.frame.height ?? 900.0
        cg.location = CGPoint(x: screenPoint.x, y: primaryH - screenPoint.y)
        cg.setIntegerValueField(.scrollWheelEventIsContinuous, value: 1)
        cg.setDoubleValueField(.scrollWheelEventFixedPtDeltaAxis1, value: Double(intPoints) / 10.0)
        cg.setIntegerValueField(.scrollWheelEventPointDeltaAxis1, value: intPoints)
        cg.setIntegerValueField(.scrollWheelEventScrollPhase, value: scrollPhase)
        cg.setIntegerValueField(.scrollWheelEventMomentumPhase, value: momentumPhase)
        cg.timestamp = CGEventTimestamp(ProcessInfo.processInfo.systemUptime * 1e9)
        SyntheticEventTargeting.target(cg, window: window, pointInWindow: pointInWindow)
        if let scrollEvent = NSEvent(cgEvent: cg) {
            targetView.scrollWheel(with: scrollEvent)
        }
    }

    // MARK: - Safarium Native 120Hz Pinch State Machine (Delegated to PinchGestureCoordinator)

    /// Returns true when the event is consumed (the webpage must not see it).
    private func handleMagnify(_ e: NSEvent) -> Bool {
        guard let tab = activeTab else { return false }
        let ctx = PinchGestureCoordinator.Context(
            activeTab: tab,
            mainPaneView: mainPaneView,
            tabOverviewView: tabOverviewView,
            currentTheme: chromeController.currentTheme,
            buildOverviewCards: { [weak self] in self?.buildOverviewCardModels() ?? [] },
            onDismissAddressBarPopover: { [weak self] in self?.dismissAddressBarPopover() },
            onSetOverviewSnapshotCapturePaused: { [weak self] paused in
                self?.setOverviewSnapshotCapturePaused(paused)
            },
            onUpdateToolbarForOverview: { [weak self] active in self?.updateToolbarForTabOverview(active) },
            onSelectTabByID: { [weak self] tid in
                guard let self, let idx = self.tabs.firstIndex(where: { $0.tabID == tid }) else { return }
                self.selectTab(at: idx)
            }
        )
        let t0 = PinchGestureCoordinator.debugPinch ? CACurrentMediaTime() : 0
        let consumed = pinchCoordinator.routeMagnify(e, context: ctx)
        if pinchCoordinator.isRoutingNativePinch {
            if pinchMetricsLink == nil {
                let link = mainPaneView.displayLink(target: self, selector: #selector(flushPinchMetrics(_:)))
                link.preferFullRefreshRate()
                link.add(to: .main, forMode: .common)
                pinchMetricsLink = link
            }
        } else if let link = pinchMetricsLink {
            flushPinchMetrics(link)
            stopPinchMetrics()
        }
        if PinchGestureCoordinator.debugPinch {
            fputs(String(format: "[pinch] work=%.2fms phase=%d\n", (CACurrentMediaTime() - t0) * 1000, Int(e.phase.rawValue)), stderr)
        }
        return consumed
    }

    private func navigateActiveTab(to url: URL) {
        guard let id = activeTab?.tabID else { return }
        navigateTab(id, to: url)
    }

    private func navigateTab(_ id: String, to url: URL) {
        guard tabs.contains(where: { $0.tabID == id }) else { return }
        if SXBrowserTab.promptForExternalURL(url, in: window) { return }
        if url.scheme?.lowercased() == "http",
           BrowserSettings.shared.warnBeforeHTTP,
           let host = url.host?.lowercased(), !host.isEmpty,
           !allowedHTTPHosts.contains(host),
           let win = window {
            let alert = NSAlert()
            alert.alertStyle = .warning
            alert.messageText = "Not Secure Connection"
            alert.informativeText = "“\(host)” does not use HTTPS encryption. Information you send or view on this website could be seen by others."
            alert.addButton(withTitle: "Try HTTPS")
            alert.addButton(withTitle: "Continue Over HTTP")
            alert.addButton(withTitle: "Cancel")
            alert.beginSheetModal(for: win) { [weak self] resp in
                guard let self, self.tabs.contains(where: { $0.tabID == id }) else { return }
                if resp == .alertFirstButtonReturn {
                    var comps = URLComponents(url: url, resolvingAgainstBaseURL: false)
                    comps?.scheme = "https"
                    if let upgraded = comps?.url {
                        self.performTabNavigation(id, to: upgraded)
                    }
                } else if resp == .alertSecondButtonReturn {
                    self.allowedHTTPHosts.insert(host)
                    self.engine.allowInsecureHTTP(forHost: host)
                    self.performTabNavigation(id, to: url)
                }
            }
            return
        }
        performTabNavigation(id, to: url)
    }

    private func performTabNavigation(_ id: String, to url: URL) {
        if activeTab?.tabID == id {
            performActiveTabNavigation(to: url)
            return
        }
        // A tab drop can finish while a different tab owns the visible view.
        // Keep its transitions, address field and first responder intact.
        guard let tab = tabs.first(where: { $0.tabID == id }) else { return }
        visuallyReadyTabIDs.remove(id)
        tabLoadErrors.removeValue(forKey: id)
        reloadingErrorTabIDs.remove(id)
        tab.loadURL(url)
    }

    private func performActiveTabNavigation(to url: URL) {
        extensionPopoverController.close()
        if tabOverviewView.isPresented || overviewOpenTarget {
            overviewOpenTarget = false
            tabOverviewView.closeAnimated()
        }
        swipeNavigationController.cancelImmediately()
        elasticScrollEngine.resetImmediately()
        let targetIsNative = (url.scheme?.lowercased() == "safarium") || InspectPageURL.isInspectURL(url)
        if let tab = activeTab {
            let outgoingPayload = (tab.isNativeInternalPage && !targetIsNative)
                ? captureOutgoingTransitionPayload(for: tab)
                : nil
            snapshotBeforeLeavingCurrentPage(for: tab, reusing: outgoingPayload)
            if let outgoingPayload {
                navigationTransitionCoordinator.beginNativeToWebTransition(
                    tabID: tab.tabID,
                    outgoingPayload: outgoingPayload
                )
            } else {
                navigationTransitionCoordinator.cancelImmediately()
                deferredRevealWebToolbarSyncTabID = nil
            }
            visuallyReadyTabIDs.remove(tab.tabID)
            tabLoadErrors.removeValue(forKey: tab.tabID)
            reloadingErrorTabIDs.remove(tab.tabID)
            tabLastActiveAt[tab.tabID] = Date()
        }
        activeTab?.loadURL(url)
        updateStartPageVisibility()
        activeTab?.focusWebContent()
    }

    private func openInitialTabs() {
        if engine.isRealChromium {
            if let overrideStr = ProcessInfo.processInfo.environment["SAFARIUM_INITIAL_URL"],
               let overrideURL = URL(string: overrideStr) {
                createNewTab(url: overrideURL, activate: true)
                return
            }
            let opensMode = BrowserSettings.shared.opensWithIndex
            if !isPrivate && (opensMode == 0 || opensMode == 1) {
                let saved = BrowserSettings.shared.savedSession()
                let savedHistories = BrowserSettings.shared.savedSessionTabHistories()
                if !saved.urls.isEmpty {
                    for (idx, u) in saved.urls.enumerated() {
                        let tab = createNewTab(url: u, activate: idx == saved.activeIndex)
                        if idx < savedHistories.count {
                            let h = savedHistories[idx]
                            tab.restoreBackForwardHistory(backURLs: h.backURLs, forwardURLs: h.forwardURLs)
                        }
                    }
                    refreshToolbarUI()
                    return
                }
            }
            let target = BrowserSettings.shared.resolvedNewWindowURL(activeTabURL: nil)
            createNewTab(url: target, activate: true)
        } else {
            createNewTab(url: URL(string: "https://apple.com"), activate: true)
        }
    }

    /// Copy of a scroll-wheel event whose vertical delta and/or scroll phases are updated safely.
    static func scrollEvent(
        _ event: NSEvent,
        withVerticalPointDelta dy: CGFloat?,
        forceScrollPhase: Int64? = nil,
        forceMomentumPhase: Int64? = nil
    ) -> NSEvent {
        if forceScrollPhase == nil && forceMomentumPhase == nil,
           dy.map({ abs($0) <= 0.01 }) ?? true {
            return event
        }
        guard let cg = event.cgEvent?.copy() else { return event }
        if let dy {
            // Order matters: writing the integer line delta recomputes the point delta (line * 8), so set the point delta last.
            let p0 = cg.getDoubleValueField(.scrollWheelEventPointDeltaAxis1)
            let k = abs(p0) > 0.01 ? Double(dy) / p0 : nil
            let fixed = k.map { cg.getDoubleValueField(.scrollWheelEventFixedPtDeltaAxis1) * $0 } ?? Double(dy) / 10.0
            let line = k.map { Int64((Double(cg.getIntegerValueField(.scrollWheelEventDeltaAxis1)) * $0).rounded()) } ?? Int64((dy / 10.0).rounded())
            cg.setIntegerValueField(.scrollWheelEventDeltaAxis1, value: line)
            cg.setDoubleValueField(.scrollWheelEventFixedPtDeltaAxis1, value: fixed)
            cg.setDoubleValueField(.scrollWheelEventPointDeltaAxis1, value: Double(dy))
            if abs(dy) <= 0.01 {
                cg.setIntegerValueField(.scrollWheelEventDeltaAxis2, value: 0)
                cg.setDoubleValueField(.scrollWheelEventFixedPtDeltaAxis2, value: 0)
                cg.setDoubleValueField(.scrollWheelEventPointDeltaAxis2, value: 0)
            }
        }
        if let forceScrollPhase {
            cg.setIntegerValueField(.scrollWheelEventScrollPhase, value: forceScrollPhase)
        }
        if let forceMomentumPhase {
            cg.setIntegerValueField(.scrollWheelEventMomentumPhase, value: forceMomentumPhase)
        }
        return NSEvent(cgEvent: cg) ?? event
    }

    func sessionSnapshot(allowHidden: Bool = true) -> BrowserSettings.SavedWindowState? {
        guard !isPrivate else { return nil }
        var urls: [String] = []
        var tabHistories: [BrowserSettings.SavedTabHistory] = []
        var savedActive = 0  // index of the active tab *within the saved list* (local/unsaveable tabs are skipped)
        for (i, tab) in tabs.enumerated() {
            if i == activeTabIndex { savedActive = urls.count }
            let h = tab.persistedBackForwardHistory
            if tab.isStartPage {
                urls.append("safarium://start")
                tabHistories.append(BrowserSettings.SavedTabHistory(backURLs: h.backURLs, forwardURLs: h.forwardURLs))
                continue
            }
            guard let u = tab.currentURL, u.isWebURL else { continue }
            urls.append(u.absoluteString)
            tabHistories.append(BrowserSettings.SavedTabHistory(backURLs: h.backURLs, forwardURLs: h.forwardURLs))
        }
        guard !urls.isEmpty else { return nil }
        let frameToSave: NSRect?
        if let window,
           (allowHidden || window.isVisible),
           !window.isMiniaturized,
           !window.styleMask.contains(.fullScreen),
           !isFullScreenTransitionInFlight,
           !isHTMLFullscreenActive,
           !isHTMLFullscreenLayerAnimating {
            lastEligibleWindowFrame = window.frame
            frameToSave = window.frame
        } else {
            frameToSave = lastEligibleWindowFrame
        }
        return BrowserSettings.SavedWindowState(
            frame: frameToSave.map { NSStringFromRect($0) },
            urls: urls,
            activeIndex: savedActive,
            isSidebarOpen: isSidebarOpen,
            tabHistories: tabHistories
        )
    }

    func persistCurrentSession() {
        if isPrivate {
            persistWindowFrameIfEligible(allowHidden: true)
            return
        }
        var urls: [String] = []
        var tabHistories: [BrowserSettings.SavedTabHistory] = []
        var savedActive = 0  // index of the active tab *within the saved list* (local/unsaveable tabs are skipped)
        for (i, tab) in tabs.enumerated() {
            if i == activeTabIndex { savedActive = urls.count }
            let h = tab.persistedBackForwardHistory
            if tab.isStartPage {
                urls.append("safarium://start")
                tabHistories.append(BrowserSettings.SavedTabHistory(backURLs: h.backURLs, forwardURLs: h.forwardURLs))
                continue
            }
            guard let u = tab.currentURL, u.isWebURL else { continue }
            urls.append(u.absoluteString)
            tabHistories.append(BrowserSettings.SavedTabHistory(backURLs: h.backURLs, forwardURLs: h.forwardURLs))
        }
        BrowserSettings.shared.saveSession(urls: urls, activeIndex: savedActive, tabHistories: tabHistories)
        persistWindowFrameIfEligible(allowHidden: true)
    }

    func eligibleFrameForPersistence(allowHidden: Bool = true) -> NSRect? {
        if let window,
           (allowHidden || window.isVisible),
           !window.isMiniaturized,
           !window.styleMask.contains(.fullScreen),
           !isFullScreenTransitionInFlight,
           !isHTMLFullscreenActive,
           !isHTMLFullscreenLayerAnimating {
            lastEligibleWindowFrame = window.frame
            return window.frame
        }
        return lastEligibleWindowFrame
    }

    func persistWindowFrameIfEligible(allowHidden: Bool = false) {
        guard let frame = eligibleFrameForPersistence(allowHidden: allowHidden) else { return }
        if isPrivate {
            (NSApp.delegate as? AppDelegate)?.recordLastPrivateWindowFrame(frame)
            return
        }
        BrowserSettings.shared.saveWindowFrame(frame)
        onSessionStateDidChange?()
    }

    func showDevToolsForActiveTab() {
        activeTab?.showDevTools()
    }

    private func applySavedZoomPolicyToOpenTabs() {
        for tab in tabs where !tab.isStartPage {
            guard let url = tab.currentURL, url.isWebURL else { continue }
            let desired = BrowserSettings.shared.pageZoomFactor(for: url)
            if abs(tab.pageZoomFactor - desired) > 0.01 {
                tab.setPageZoomFactor(desired)
            }
        }
    }

    // MARK: - Tab Lifecycle

    @discardableResult
    func createNewTab(
        url: URL? = nil,
        activate: Bool = true,
        atIndex insertionIndex: Int? = nil,
        pinned: Bool = false,
        openedFromLink: Bool = false,
        openerTabID: String? = nil
    ) -> BrowserTabEngine {
        let resolvedOpenerID: String? = openedFromLink ? (openerTabID ?? activeTab?.tabID) : nil
        let tab = engine.createTab(initialURL: url, parentView: webContentHost, isPrivate: isPrivate, active: activate)
        tab.delegate = self
        syncPageTopInset(for: tab)
        if let url, url.isWebURL, let rawHost = url.host, !rawHost.isEmpty {
            let cleanHost = PrivacyDomainClassifier.sanitizeHostForStorage(rawHost)
            let sec = resolvedSecurityState(for: tab, url: url, cleanHost: cleanHost)
            let prot = effectiveProtectionsEnabled(forHost: cleanHost)
            PrivacyReportStore.shared.resetTabStats(
                forTabID: tab.tabID,
                host: cleanHost,
                isPrivate: isPrivate,
                securityState: sec,
                protectionsEnabled: prot
            )
        } else {
            PrivacyReportStore.shared.resetTabStats(
                forTabID: tab.tabID,
                host: "",
                isPrivate: isPrivate,
                securityState: .internalPage,
                protectionsEnabled: BrowserSettings.shared.preventCrossSiteTracking
            )
        }
        let pinnedCount = tabs.filter { pinnedTabIDs.contains($0.tabID) }.count
        let targetIndex: Int
        if let requested = insertionIndex {
            if pinned {
                targetIndex = max(0, min(pinnedCount, requested))
            } else {
                targetIndex = max(pinnedCount, min(tabs.count, requested))
            }
        } else if pinned {
            targetIndex = pinnedCount
        } else if !openedFromLink {
            // ⌘T, the + button, restored and programmatic tabs go to the end (Safari); only tabs a link opens sit
            // next to the tab they came from.
            targetIndex = tabs.count
        } else if !tabs.isEmpty {
            let anchorIndex = resolvedOpenerID.flatMap { id in tabs.firstIndex(where: { $0.tabID == id }) } ?? activeTabIndex
            if let chainID = unvisitedChildTabChainEndID,
               let chainIdx = tabs.firstIndex(where: { $0.tabID == chainID }),
               chainIdx >= anchorIndex {
                targetIndex = max(pinnedCount, min(tabs.count, chainIdx + 1))
            } else {
                targetIndex = max(pinnedCount, min(tabs.count, anchorIndex + 1))
            }
        } else {
            targetIndex = tabs.count
        }
        tabs.insert(tab, at: targetIndex)
        if openedFromLink {
            linkOpenedTabIDs.insert(tab.tabID)
        }
        if let resolvedOpenerID, resolvedOpenerID != tab.tabID {
            tabOpenerID[tab.tabID] = resolvedOpenerID
        }
        if pinned {
            pinnedTabIDs.insert(tab.tabID)
        } else if !activate && openedFromLink {
            unvisitedChildTabChainEndID = tab.tabID
        } else {
            unvisitedChildTabChainEndID = nil
        }
        if !activate, targetIndex <= activeTabIndex, tabs.count > 1 {
            activeTabIndex += 1
        }
        if activate {
            let newIndex = targetIndex
            if tabOverviewView.isPresented || overviewOpenTarget {
                setTabViewVisible(tab, visible: false)
                overviewOpenTarget = false
                updateToolbarForTabOverview(false)
                let snap: NSImage?
                if tab.isStartPage {
                    snap = captureStartPageSnapshot(allowCached: true)
                    applyStartPageChrome(animated: true)
                } else if tab.isHistoryPage {
                    snap = captureHistoryPageSnapshot()
                } else {
                    snap = tab.cachedSnapshot
                }
                let cardModel = TabOverviewView.CardModel(
                    id: tab.tabID,
                    title: tab.title,
                    url: tab.currentURL,
                    favicon: tab.favicon,
                    snapshot: snap,
                    isActive: true
                )
                tabOverviewView.closeAnimatedIntoNewCard(
                    cardModel,
                    beforeHide: { [weak self] in
                        guard let self, let idx = self.tabs.firstIndex(where: { $0.tabID == tab.tabID }) else { return }
                        self.selectTab(at: idx, skipOverviewClose: true)
                    },
                    completion: { [weak self] in
                        if tab.isStartPage {
                            self?.tabAddressBar.focusAddressBar()
                        }
                    }
                )
                return tab
            }
            selectTab(at: newIndex)
            if tab.isStartPage {
                DispatchQueue.main.async { [weak self, weak tab] in
                    guard let self, let tab, self.activeTab === tab else { return }
                    self.tabAddressBar.focusAddressBar()
                }
            }
        } else {
            setTabViewVisible(tab, visible: false)
            refreshToolbarUI()
        }
        if !isPrivate { onSessionStateDidChange?() }
        return tab
    }

    var webContentHostSubviewsForTesting: [NSView] { webContentHost.subviews }
    var webContentHostVisibleTabViewsForTesting: [NSView] {
        webContentHost.visibleTabViewsExcludingOccluder()
    }
    var webContentHostVisibleTabsAboveOccluderForTesting: [NSView] {
        webContentHost.visibleTabViewsAboveOccluder()
    }
    var maxWarmBackgroundTabsForTesting: Int { maxWarmBackgroundTabs }

    /// Hides the Chromium views of tabs switched away from, once the active tab has had time to reach the screen.
    private func scheduleDeferredTabHides(fallbackDelay: TimeInterval) {
        guard !deferredHiddenTabIDs.isEmpty else { return }
        deferredTabHideGeneration &+= 1
        let gen = deferredTabHideGeneration
        DispatchQueue.main.asyncAfter(deadline: .now() + fallbackDelay) { [weak self] in
            guard let self, self.deferredTabHideGeneration == gen else { return }
            self.flushDeferredTabHides()
        }
    }

    private func flushDeferredTabHides() {
        deferredHideReadyToFlush = true
        let readyIDs = deferredHiddenTabIDs.subtracting(standbyCaptureInFlightTabIDs)
        deferredHiddenTabIDs.subtract(readyIDs)
        let activeID = activeTab?.tabID
        for tab in tabs where readyIDs.contains(tab.tabID) && tab.tabID != activeID {
            setTabViewVisible(tab, visible: false)
        }
    }

    private func setTabViewVisible(_ tab: BrowserTabEngine, visible: Bool, keepWarm: Bool = false) {
        let shouldShowChromium = visible && !tab.isNativeInternalPage
        let shouldKeepWarm = !shouldShowChromium && keepWarm && !tab.isNativeInternalPage && tab.isSurfaceWarm
        let view = tab.contentView
        if shouldKeepWarm {
            // Keep the hostView and Chromium RenderWidgetHostViewCocoa unhidden in GPU memory behind
            // `webContentHost`'s opaque divider so switching back is an instant 0 ms z-order swap.
            tab.setTabActive(false, keepSurfaceWarm: true)
            return
        }
        let targetHidden = !shouldShowChromium
        let targetAlpha: CGFloat = shouldShowChromium ? 1.0 : 0.0
        let subviewsMatch = view.subviews.allSatisfy {
            $0.isHidden == targetHidden && abs($0.alphaValue - targetAlpha) < 0.01 && ($0.layer?.isHidden ?? targetHidden) == targetHidden
        }
        if view.isHidden == targetHidden && abs(view.alphaValue - targetAlpha) < 0.01 && (view.layer?.isHidden ?? targetHidden) == targetHidden && subviewsMatch {
            // Already visible on screen (e.g. returning to a warm background tab): still notify BrowserCore
            // so focus, active state, and color sampling activate immediately without toggling `isHidden`.
            if shouldShowChromium {
                tab.setTabActive(true, keepSurfaceWarm: false)
            }
            return
        }
        tab.setTabActive(shouldShowChromium, keepSurfaceWarm: false)
        view.isHidden = targetHidden
        view.alphaValue = targetAlpha
        view.layer?.isHidden = targetHidden
        for sub in view.subviews {
            sub.isHidden = targetHidden
            sub.alphaValue = targetAlpha
            sub.layer?.isHidden = targetHidden
        }
    }

    private func touchWarmBackgroundTab(_ tabID: String) {
        warmBackgroundTabIDs.removeAll(where: { $0 == tabID })
        warmBackgroundTabIDs.append(tabID)
    }

    private func trimWarmBackgroundTabsIfNeeded(limit: Int) {
        let cap = max(0, limit)
        let activeID = activeTab?.tabID
        // Drop stale IDs for closed/native tabs first.
        let validWebIDs = Set(tabs.filter { !$0.isNativeInternalPage && $0.tabID != activeID }.map(\.tabID))
        warmBackgroundTabIDs.removeAll(where: { !validWebIDs.contains($0) })
        while warmBackgroundTabIDs.count > cap {
            // Prefer evicting non-pinned oldest tabs first.
            let evictIdx = warmBackgroundTabIDs.firstIndex { id in
                !pinnedTabIDs.contains(id)
            } ?? 0
            let evictedID = warmBackgroundTabIDs.remove(at: evictIdx)
            guard let evictedTab = tabs.first(where: { $0.tabID == evictedID }),
                  evictedTab.tabID != activeID,
                  !evictedTab.contentView.isHidden else {
                continue
            }
            evictWarmTabToCold(evictedTab)
        }
    }

    private func evictWarmTabToCold(_ tab: BrowserTabEngine) {
        let evictedID = tab.tabID
        deferredHiddenTabIDs.insert(evictedID)
        standbyCaptureInFlightTabIDs.insert(evictedID)
        tab.captureStandbyBeforeHide { [weak self] in
            guard let self else { return }
            self.standbyCaptureInFlightTabIDs.remove(evictedID)
            if self.deferredHiddenTabIDs.contains(evictedID) &&
                self.activeTab?.tabID != evictedID &&
                !self.warmBackgroundTabIDs.contains(evictedID) {
                self.deferredHiddenTabIDs.remove(evictedID)
                if let targetTab = self.tabs.first(where: { $0.tabID == evictedID }) {
                    self.setTabViewVisible(targetTab, visible: false, keepWarm: false)
                }
            }
        }
        scheduleDeferredTabHides(fallbackDelay: 0.7)
    }

    private func performActionOnLocalTab(
        id tabID: String,
        action: (SafariWindowController, Int, BrowserTabEngine) -> Void
    ) {
        let controllers = NSApp?.windows.compactMap { $0.windowController as? SafariWindowController } ?? []
        let allControllers = controllers.contains(where: { $0 === self }) ? controllers : [self] + controllers
        for wc in allControllers {
            if let idx = wc.tabs.firstIndex(where: { $0.tabID == tabID }) {
                action(wc, idx, wc.tabs[idx])
                return
            }
        }
    }

    private func updateStartPageVisibility() {
        guard let tab = activeTab else {
            startPageView.isHidden = true
            historyPageView.isHidden = true
            inspectPageView.isHidden = true
            pageLoadErrorView.isHidden = true
            return
        }
        let isStart = tab.isStartPage
        let isHistory = tab.isHistoryPage
        let isInspect = tab.isInspectPage
        let isNative = isStart || isHistory || isInspect
        let loadError = isNative ? nil : tabLoadErrors[tab.tabID]
        let wasShowingStart = !startPageView.isHidden
        let wasShowingHistory = !historyPageView.isHidden
        let wasShowingInspect = !inspectPageView.isHidden
        let wasShowingError = !pageLoadErrorView.isHidden

        // Fast-path for normal webpage-to-webpage link clicks: Start/History/Inspect/Error views are already hidden
        // and the tab's Chromium view is already visible. Touching frost/chrome/subview visibility here
        // triggers a visible flicker while Chromium commits the next document.
        if !isNative && loadError == nil && !wasShowingStart && !wasShowingHistory && !wasShowingInspect && !wasShowingError && !tab.contentView.isHidden {
            return
        }

        startPageView.isHidden = !isStart
        historyPageView.isHidden = !isHistory
        inspectPageView.isHidden = !isInspect
        if isStart {
            startPageView.flushPendingUpdatesIfVisible()
        } else if isHistory {
            historyPageView.reloadIfVisible()
        } else if isInspect {
            inspectPageView.setSection(tab.inspectPageSection, notifyOwner: false)
            inspectPageView.reloadIfVisible()
        }
        if let loadError {
            pageLoadErrorView.configure(error: loadError)
            pageLoadErrorView.isHidden = false
            warmBackgroundTabIDs.removeAll(where: { $0 == tab.tabID })
            setTabViewVisible(tab, visible: false, keepWarm: false)
            webContentHost.orderActiveTabFrontmost(nil)
            swipeNavigationController.setActiveTargetView(pageLoadErrorView)
            let errColor = PageLoadErrorView.backdropColor
            chromeController.apply(sample: TopEdgeColorSample(color: errColor), animated: true)
            toolbarFrostView.apply(prefersLightInk: false, customVeilColor: errColor, animated: true)
        } else {
            pageLoadErrorView.isHidden = true
            setTabViewVisible(tab, visible: true)
            if isNative {
                webContentHost.orderActiveTabFrontmost(nil)
            } else {
                warmBackgroundTabIDs.removeAll(where: { $0 == tab.tabID })
                webContentHost.orderActiveTabFrontmost(tab.contentView)
            }
            let targetView: NSView = isStart ? startPageView : (isHistory ? historyPageView : (isInspect ? inspectPageView : webContentHost))
            swipeNavigationController.setActiveTargetView(targetView)
            if isStart {
                applyStartPageChrome(animated: true)
            } else if isHistory {
                let histColor = historyPageView.effectiveTopColor
                chromeController.apply(sample: TopEdgeColorSample(color: histColor), animated: true)
                toolbarFrostView.apply(prefersLightInk: historyPageView.prefersDarkAppearance, customVeilColor: histColor, animated: true)
            } else if isInspect {
                let inspectColor = inspectPageView.effectiveTopColor
                chromeController.apply(sample: TopEdgeColorSample(color: inspectColor), animated: true)
                toolbarFrostView.apply(prefersLightInk: inspectPageView.prefersDarkAppearance, customVeilColor: inspectColor, animated: true)
            } else {
                if navigationTransitionCoordinator.isHoldingNativeToWebVeil,
                   navigationTransitionCoordinator.activeTabID == tab.tabID {
                    // Hold toolbar frost harmonious with the visible native freeze-frame veil until
                    // the incoming webpage paints (or veil reveal begins), preventing a premature tint snap.
                    deferredRevealWebToolbarSyncTabID = tab.tabID
                } else {
                    deferredRevealWebToolbarSyncTabID = nil
                    applyActiveWebToolbarChrome(for: tab, animated: true)
                }
            }
        }
    }

    private var defaultWebPrepaintCanvasColor: NSColor {
        if isPrivate {
            return NSColor(srgbRed: 28.0 / 255.0, green: 28.0 / 255.0, blue: 30.0 / 255.0, alpha: 1.0)
        }
        let app = window?.effectiveAppearance ?? NSApp?.effectiveAppearance
        let isDark = app?.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua
        return isDark
            ? NSColor(srgbRed: 28.0 / 255.0, green: 28.0 / 255.0, blue: 30.0 / 255.0, alpha: 1.0)
            : NSColor(srgbRed: 1.0, green: 1.0, blue: 1.0, alpha: 1.0)
    }

    private func effectiveEdgeFixedHeaderColor(for tab: BrowserTabEngine?, resolvedFixed: NSColor?) -> NSColor? {
        guard let resolvedFixed else { return nil }
        if let rawFixed = tab?.fixedHeaderColor, rawFixed.alphaComponent >= 0.98 {
            return rawFixed.withAlphaComponent(1.0)
        }
        return resolvedFixed
    }

    private func applyStartPageChrome(animated: Bool) {
        let previous = chromeController.currentTheme
        let color = startPageView.effectiveTopColor
        chromeController.apply(sample: TopEdgeColorSample(color: color), animated: animated, isStartPage: true)
        // Equal samples skip the theme callback, even if the page type changed.
        if previous == chromeController.currentTheme {
            applyAdaptiveTheme(previous, animated: animated)
        }
    }

    private func syncWebToolbarFrost(fixedColor: NSColor?, animated: Bool) {
        let effective = chromeController.currentTheme
        let activeColor = fixedColor ?? effective.sampledColor
        // Preserve the sampled/resolved toolbar top tone in `sampledColor` while passing the exact
        // DOM fixed header color in `fixedHeaderColor` for opaque bars so the toolbar matches
        // the header at `webPageTopInset` with zero sharp seam.
        let edgeFixedColor = effectiveEdgeFixedHeaderColor(for: activeTab, resolvedFixed: fixedColor)
        toolbarFrostView.apply(
            prefersLightInk: effective.prefersLightInk,
            sampledColor: activeColor,
            customVeilColor: nil,
            fixedHeaderColor: edgeFixedColor,
            animated: animated
        )
        if !sidebarView.isHidden {
            sidebarView.applyTintColor(activeColor, prefersLightInk: effective.prefersLightInk, animated: animated)
        }
        let backdrop = activeTab?.pageBackgroundColor ?? defaultWebPrepaintCanvasColor
        extensionBackdropFill.layer?.backgroundColor = backdrop.cgColor
        webViewportScrollerView.setSurfaceDark(chromeController.currentTheme.prefersLightInk)
    }

    private func resolvedFixedHeaderColor(for tab: BrowserTabEngine, sampleOverride: NSColor? = nil) -> NSColor? {
        // The layout viewport can retain a fixed bar after a pinch has moved
        // it away from the visual viewport. Ignore late header callbacks too.
        guard tab.pageScale <= 1.001, let fixed = tab.fixedHeaderColor else { return nil }
        // Translucent/frosted fixed headers (e.g. YouTube rgba(255,255,255,0.9) + blur(48px)) vary horizontally
        // as content scrolls underneath. Keep their true CSS base color and alpha so ToolbarGlassView blends
        // seamlessly into the frosted bar instead of painting a stale single-color opaque stripe across the bar.
        if fixed.alphaComponent < 0.98 {
            return fixed
        }
        if let sample = (sampleOverride ?? tab.lastTopEdgeColorSample?.color)?.usingColorSpace(.sRGB),
           let f = fixed.usingColorSpace(.sRGB) {
            let delta = max(
                abs(sample.redComponent - f.redComponent),
                abs(sample.greenComponent - f.greenComponent),
                abs(sample.blueComponent - f.blueComponent)
            )
            if delta <= 0.06 {
                return sample.withAlphaComponent(1.0)
            }
        }
        return fixed.withAlphaComponent(1.0)
    }

    private func applyActiveWebToolbarChrome(for tab: BrowserTabEngine, animated: Bool) {
        let fixedColor = resolvedFixedHeaderColor(for: tab)
        let page = tab.pageBackgroundColor ?? defaultWebPrepaintCanvasColor
        let color = fixedColor ?? tab.lastTopEdgeColorSample?.color ?? page
        let previous = chromeController.currentTheme
        chromeController.apply(sample: TopEdgeColorSample(color: color), animated: animated)
        if previous == chromeController.currentTheme {
            syncWebToolbarFrost(fixedColor: fixedColor, animated: animated)
        }
    }

    // MARK: - Navigation History Snapshots & Trackpad Swipe Helpers

    private func captureViewBitmap(_ view: NSView) -> NSImage? {
        guard view.bounds.width > 1, view.bounds.height > 1,
              let rep = view.bitmapImageRepForCachingDisplay(in: view.bounds) else { return nil }
        view.cacheDisplay(in: view.bounds, to: rep)
        let img = NSImage(size: view.bounds.size)
        img.addRepresentation(rep)
        return img
    }

    private func captureCurrentDisplaySnapshot(for tab: BrowserTabEngine) -> NSImage? {
        if tab.isStartPage {
            return captureViewBitmap(startPageView)
        }
        if tab.isHistoryPage {
            return captureViewBitmap(historyPageView)
        }
        if tab.isInspectPage {
            return captureViewBitmap(inspectPageView)
        }
        if tabLoadErrors[tab.tabID] != nil {
            return captureViewBitmap(pageLoadErrorView)
        }
        return tab.cachedSnapshot ?? NavigationSnapshotStore.shared.snapshot(tabID: tab.tabID, entryID: tab.currentNavigationEntryID)?.image
    }

    private func snapshotBeforeLeavingCurrentPage(for tab: BrowserTabEngine, reusing payload: NavigationSnapshotPayload? = nil) {
        // Web pages are already captured in settled JPEG form by BrowserCore keyed by exact CefNavigationEntry ID.
        // Only native AppKit surfaces (Start Page / History / Inspect / Error) need a synchronous bitmap capture on leave.
        let entryID = tab.currentNavigationEntryID
        guard entryID != 0 else { return }
        if tab.isStartPage {
            if let img = payload?.image ?? captureViewBitmap(startPageView) {
                NavigationSnapshotStore.shared.storeImage(
                    img,
                    tabID: tab.tabID,
                    entryID: NavigationSnapshotStore.startPageEntryID,
                    logicalSize: startPageView.bounds.size,
                    backgroundColor: startPageView.effectiveTopColor
                )
            }
        } else if tab.isHistoryPage {
            if let img = payload?.image ?? captureViewBitmap(historyPageView) {
                NavigationSnapshotStore.shared.storeImage(
                    img,
                    tabID: tab.tabID,
                    entryID: NavigationSnapshotStore.historyPageEntryID,
                    logicalSize: historyPageView.bounds.size,
                    backgroundColor: historyPageView.effectiveTopColor
                )
            }
        } else if tab.isInspectPage {
            if let img = payload?.image ?? captureViewBitmap(inspectPageView) {
                NavigationSnapshotStore.shared.storeImage(
                    img,
                    tabID: tab.tabID,
                    entryID: NavigationSnapshotStore.inspectPageEntryID,
                    logicalSize: inspectPageView.bounds.size,
                    backgroundColor: inspectPageView.effectiveTopColor
                )
            }
        } else if tabLoadErrors[tab.tabID] != nil {
            if let img = payload?.image ?? captureViewBitmap(pageLoadErrorView) {
                NavigationSnapshotStore.shared.storeImage(
                    img,
                    tabID: tab.tabID,
                    entryID: entryID,
                    logicalSize: pageLoadErrorView.bounds.size,
                    backgroundColor: PageLoadErrorView.backdropColor
                )
            }
        }
    }

    func canSwipeBackToClose(_ tab: BrowserTabEngine) -> Bool {
        !tab.canGoBack && tabs.count > 1 && linkOpenedTabIDs.contains(tab.tabID)
    }

    private func swipeBackCloseDestinationTab(for tab: BrowserTabEngine) -> BrowserTabEngine? {
        guard canSwipeBackToClose(tab),
              let idx = tabs.firstIndex(where: { $0.tabID == tab.tabID }) else { return nil }
        if let openerID = tabOpenerID[tab.tabID],
           let opener = tabs.first(where: { $0.tabID == openerID }) {
            return opener
        }
        let fallbackIdx = (idx + 1 < tabs.count) ? (idx + 1) : (idx - 1)
        guard fallbackIdx >= 0 && fallbackIdx < tabs.count, fallbackIdx != idx else { return nil }
        return tabs[fallbackIdx]
    }

    private func snapshotPayload(forBackgroundTab tab: BrowserTabEngine) -> NavigationSnapshotPayload? {
        if tab.isStartPage {
            guard let img = captureStartPageSnapshot(allowCached: true) else { return nil }
            return NavigationSnapshotPayload(
                image: img,
                logicalSize: startPageView.bounds.size,
                backgroundColor: startPageView.effectiveTopColor,
                isFullBleedBehindToolbar: true
            )
        }
        if tab.isHistoryPage {
            guard let img = captureHistoryPageSnapshot() else { return nil }
            return NavigationSnapshotPayload(
                image: img,
                logicalSize: historyPageView.bounds.size,
                backgroundColor: historyPageView.effectiveTopColor,
                isFullBleedBehindToolbar: true
            )
        }
        if let stored = NavigationSnapshotStore.shared.snapshot(tabID: tab.tabID, entryID: tab.currentNavigationEntryID) {
            return stored
        }
        if let cached = tab.cachedSnapshot {
            let bg = tab.pageBackgroundColor ?? tab.lastTopEdgeColorSample?.color ?? defaultWebPrepaintCanvasColor
            return NavigationSnapshotPayload(
                image: cached,
                logicalSize: webContentHost.bounds.size,
                backgroundColor: bg,
                isFullBleedBehindToolbar: true
            )
        }
        return nil
    }

    /// Ends the trackpad scroll interaction now (normally run 0.18 s after the last scroll event).
    private func endTrackpadScrollInteraction() {
        scrollIdleWorkItem?.cancel()
        scrollIdleWorkItem = nil
        isTrackpadScrollActive = false
        guard !elasticScrollEngine.isElasticInteractionActive && !nativePullToRefreshController.isActive && !pinchCoordinator.isActive else { return }
        activeTab?.setScrollInteractionActive(false)
    }

    private func resolveSwipeSnapshot(for direction: SwipeNavigationController.Direction) -> NavigationSnapshotPayload? {
        guard let tab = activeTab else { return nil }
        if direction == .back, !tab.canGoBack, let destTab = swipeBackCloseDestinationTab(for: tab) {
            return snapshotPayload(forBackgroundTab: destTab)
        }
        let targetEntryID = (direction == .back) ? tab.previousNavigationEntryID : tab.nextNavigationEntryID
        if let payload = NavigationSnapshotStore.shared.snapshot(tabID: tab.tabID, entryID: targetEntryID) {
            return payload
        }
        // Lazy fallback for native Start Page if navigating back before a snapshot was stored
        if targetEntryID == NavigationSnapshotStore.startPageEntryID {
            let wasHidden = startPageView.isHidden
            startPageView.isHidden = false
            startPageView.layoutSubtreeIfNeeded()
            let snap = captureViewBitmap(startPageView)
            startPageView.isHidden = wasHidden
            if let snap {
                let payload = NavigationSnapshotPayload(
                    image: snap,
                    logicalSize: startPageView.bounds.size,
                    backgroundColor: startPageView.effectiveTopColor,
                    isFullBleedBehindToolbar: true
                )
                NavigationSnapshotStore.shared.storeImage(
                    snap,
                    tabID: tab.tabID,
                    entryID: NavigationSnapshotStore.startPageEntryID,
                    logicalSize: startPageView.bounds.size,
                    backgroundColor: startPageView.effectiveTopColor,
                    isFullBleedBehindToolbar: true
                )
                return payload
            }
        }
        return nil
    }

    private func captureOutgoingTransitionPayload(for tab: BrowserTabEngine) -> NavigationSnapshotPayload? {
        if tab.isStartPage {
            guard let img = captureViewBitmap(startPageView) else { return nil }
            return NavigationSnapshotPayload(
                image: img,
                logicalSize: startPageView.bounds.size,
                backgroundColor: startPageView.effectiveTopColor,
                isFullBleedBehindToolbar: true
            )
        }
        if tab.isHistoryPage {
            guard let img = captureViewBitmap(historyPageView) else { return nil }
            return NavigationSnapshotPayload(
                image: img,
                logicalSize: historyPageView.bounds.size,
                backgroundColor: historyPageView.effectiveTopColor,
                isFullBleedBehindToolbar: true
            )
        }
        if tab.isInspectPage {
            guard let img = captureViewBitmap(inspectPageView) else { return nil }
            return NavigationSnapshotPayload(
                image: img,
                logicalSize: inspectPageView.bounds.size,
                backgroundColor: inspectPageView.effectiveTopColor,
                isFullBleedBehindToolbar: true
            )
        }
        if tabLoadErrors[tab.tabID] != nil {
            guard let img = captureViewBitmap(pageLoadErrorView) else { return nil }
            return NavigationSnapshotPayload(
                image: img,
                logicalSize: pageLoadErrorView.bounds.size,
                backgroundColor: PageLoadErrorView.backdropColor,
                isFullBleedBehindToolbar: true
            )
        }
        if let stored = NavigationSnapshotStore.shared.snapshot(tabID: tab.tabID, entryID: tab.currentNavigationEntryID) {
            return stored
        }
        if let cached = tab.cachedSnapshot {
            let bg = tab.pageBackgroundColor ?? tab.lastTopEdgeColorSample?.color ?? defaultWebPrepaintCanvasColor
            return NavigationSnapshotPayload(
                image: cached,
                logicalSize: webContentHost.bounds.size,
                backgroundColor: bg,
                isFullBleedBehindToolbar: true
            )
        }
        if let liveWeb = captureViewBitmap(webContentHost) {
            let bg = tab.pageBackgroundColor ?? tab.lastTopEdgeColorSample?.color ?? defaultWebPrepaintCanvasColor
            return NavigationSnapshotPayload(
                image: liveWeb,
                logicalSize: webContentHost.bounds.size,
                backgroundColor: bg,
                isFullBleedBehindToolbar: true
            )
        }
        return nil
    }

    func navigateBackInActiveTab() {
        extensionPopoverController.close()
        guard let tab = activeTab, tab.canGoBack else { return }
        let fromSwipeCommit = swipeNavigationController.isHoldingCommittedSnapshot
        let outgoing = (!fromSwipeCommit && tab.isNativeInternalPage) ? captureOutgoingTransitionPayload(for: tab) : nil
        snapshotBeforeLeavingCurrentPage(for: tab, reusing: outgoing)
        // Web -> web: BrowserCore keeps the current page frozen until the destination has painted (like Safari's
        // instant back/forward). Only a native page (Start Page, History...) needs holding here, because its web
        // view is hidden and BrowserCore has nothing on screen to copy. No crossfade with an old stored snapshot:
        // it never matches the live page and reads as ghosting.
        if !fromSwipeCommit && tab.isNativeInternalPage {
            navigationTransitionCoordinator.beginProgrammaticHistoryTransition(
                tabID: tab.tabID,
                direction: .back,
                outgoingPayload: outgoing,
                destinationPayload: nil
            )
        }
        tabLoadErrors.removeValue(forKey: tab.tabID)
        tab.goBack(fromSwipe: fromSwipeCommit)
    }

    func navigateForwardInActiveTab() {
        extensionPopoverController.close()
        guard let tab = activeTab, tab.canGoForward else { return }
        let fromSwipeCommit = swipeNavigationController.isHoldingCommittedSnapshot
        let outgoing = (!fromSwipeCommit && tab.isNativeInternalPage) ? captureOutgoingTransitionPayload(for: tab) : nil
        snapshotBeforeLeavingCurrentPage(for: tab, reusing: outgoing)
        // Web -> web: BrowserCore keeps the current page frozen until the destination has painted (like Safari's
        // instant back/forward). Only a native page (Start Page, History...) needs holding here, because its web
        // view is hidden and BrowserCore has nothing on screen to copy. No crossfade with an old stored snapshot:
        // it never matches the live page and reads as ghosting.
        if !fromSwipeCommit && tab.isNativeInternalPage {
            navigationTransitionCoordinator.beginProgrammaticHistoryTransition(
                tabID: tab.tabID,
                direction: .forward,
                outgoingPayload: outgoing,
                destinationPayload: nil
            )
        }
        tabLoadErrors.removeValue(forKey: tab.tabID)
        tab.goForward(fromSwipe: fromSwipeCommit)
    }

    private final class BackForwardHistoryMenuBox: NSObject {
        let entry: NavigationHistoryEntry
        let direction: SwipeNavigationController.Direction

        init(entry: NavigationHistoryEntry, direction: SwipeNavigationController.Direction) {
            self.entry = entry
            self.direction = direction
        }
    }

    private static func truncatedHistoryMenuTitle(_ raw: String, maxLength: Int) -> String {
        let collapsed = raw
            .replacingOccurrences(of: "\n", with: " ")
            .replacingOccurrences(of: "\r", with: " ")
            .trimmingCharacters(in: .whitespacesAndNewlines)
        guard collapsed.count > maxLength, maxLength > 1 else { return collapsed }
        return String(collapsed.prefix(maxLength - 1)) + "…"
    }

    func buildBackForwardHistoryMenu(direction: SwipeNavigationController.Direction) -> NSMenu? {
        extensionPopoverController.close()
        guard let tab = activeTab else { return nil }
        let entries = (direction == .back) ? tab.backHistoryEntries() : tab.forwardHistoryEntries()
        guard !entries.isEmpty else { return nil }

        let menu = NSMenu(title: direction == .back ? "Back" : "Forward")
        menu.autoenablesItems = false

        let capped = Array(entries.prefix(25))
        for entry in capped {
            let title = Self.truncatedHistoryMenuTitle(entry.title, maxLength: 60)
            let box = BackForwardHistoryMenuBox(entry: entry, direction: direction)

            let item = NSMenuItem(
                title: title.isEmpty ? "Untitled" : title,
                action: #selector(handleBackForwardHistoryMenuItem(_:)),
                keyEquivalent: ""
            )
            item.target = self
            item.representedObject = box
            menu.addItem(item)

            if let url = entry.url,
               !url.absoluteString.isEmpty,
               url.scheme?.lowercased() != "safarium" {
                let altTitle = Self.truncatedHistoryMenuTitle(url.absoluteString, maxLength: 72)
                let altItem = NSMenuItem(
                    title: altTitle,
                    action: #selector(handleBackForwardHistoryMenuItem(_:)),
                    keyEquivalent: ""
                )
                altItem.target = self
                altItem.representedObject = box
                altItem.isAlternate = true
                altItem.keyEquivalentModifierMask = [.option]
                menu.addItem(altItem)
            }
        }

        menu.addItem(.separator())
        let customizeItem = NSMenuItem(
            title: "Customize Toolbar…",
            action: #selector(menuCustomizeToolbarAction),
            keyEquivalent: ""
        )
        customizeItem.target = self
        customizeItem.image = AssetLoader.shared.symbol(named: "wrench.adjustable", pointSize: 13.0, weight: .regular)
        menu.addItem(customizeItem)
        return menu
    }

    @objc private func handleBackForwardHistoryMenuItem(_ sender: NSMenuItem) {
        guard let box = sender.representedObject as? BackForwardHistoryMenuBox else { return }
        navigateInActiveTab(toHistoryEntry: box.entry, direction: box.direction)
    }

    func navigateInActiveTab(
        toHistoryEntry entry: NavigationHistoryEntry,
        direction: SwipeNavigationController.Direction
    ) {
        extensionPopoverController.close()
        guard let tab = activeTab else { return }
        let outgoing = tab.isNativeInternalPage ? captureOutgoingTransitionPayload(for: tab) : nil
        snapshotBeforeLeavingCurrentPage(for: tab, reusing: outgoing)
        if tab.isNativeInternalPage {
            navigationTransitionCoordinator.beginProgrammaticHistoryTransition(
                tabID: tab.tabID,
                direction: direction,
                outgoingPayload: outgoing,
                destinationPayload: nil
            )
        }
        tabLoadErrors.removeValue(forKey: tab.tabID)
        tab.navigateToHistoryEntry(entry)
    }

    func selectTab(at index: Int, animatedTabBar: Bool? = nil, skipOverviewClose: Bool = false) {
        guard index >= 0 && index < tabs.count else { return }
        let clearedMultiSelection = !selectedTabIDs.isEmpty
        selectedTabIDs.removeAll()
        selectionAnchorTabID = tabs[index].tabID
        let didChangeActiveTab = (index != activeTabIndex)
        if !didChangeActiveTab && clearedMultiSelection {
            refreshToolbarUI(animatedTabBar: false)
        }
        if didChangeActiveTab {
            unvisitedChildTabChainEndID = nil
            if isDistractionControlActive {
                finishDistractionControl(commit: false)
            }
        }
        tabHoverPreviewController.dismiss(animated: false)
        verticalTabRailView.dismissHoverPill()
        extensionPopoverController.close()
        if !skipOverviewClose && (tabOverviewView.isPresented || overviewOpenTarget) {
            overviewOpenTarget = false
            tabOverviewView.closeAnimated()
        }
        let now = CACurrentMediaTime()
        let onScreenTabID = activeTab?.tabID
        if let outgoingTab = activeTab {
            outgoingTab.endPageOvershoot()
            outgoingTab.setScrollInteractionActive(false)
            outgoingTab.setPinchInteractionActive(false)
            if outgoingTab.tabID != tabs[index].tabID {
                if isHTMLFullscreenActive, htmlFullscreenTabID == outgoingTab.tabID {
                    outgoingTab.exitHTMLFullscreen()
                    setHTMLFullscreenActive(false, for: outgoingTab, toggleWindowIfNeeded: true)
                }
                if htmlFullscreenBrowserPlaceholderLayer != nil,
                   htmlFullscreenPlaceholderTabID == outgoingTab.tabID || !isHTMLFullscreenActive {
                    removeHTMLFullscreenBrowserPlaceholder(animated: false)
                }
                if !isHTMLFullscreenActive, htmlFullscreenOverlayLayer != nil || htmlFullscreenTransitionBackdropLayer != nil {
                    cleanupHTMLFullscreenTransitionLayers(window: window)
                }
                tabLastBackgroundedAt[outgoingTab.tabID] = now
            }
        }
        elasticScrollEngine.resetImmediately()
        nativePullToRefreshController.resetImmediately()
        webViewportScrollerView.hideImmediately()
        swipeNavigationController.cancelImmediately()
        navigationTransitionCoordinator.cancelImmediately()
        deferredRevealWebToolbarSyncTabID = nil
        stopPinchMetrics()
        pinchCoordinator.reset()
        // A scroll that began on the outgoing tab never delivers its end phase here; left set, it would keep
        // deferring every theme change (stale light/dark ink on the incoming tab's toolbar).
        scrollIdleWorkItem?.cancel()
        scrollIdleWorkItem = nil
        isTrackpadScrollActive = false
        dismissAddressBarPopover(animated: false)
        if tabAddressBar.isAddressBarEditing {
            tabAddressBar.endAddressEditing(restoreURL: true)
            if let win = window, win.firstResponder is NSTextView {
                win.makeFirstResponder(win)
            }
        }
        activeTabIndex = index
        if didChangeActiveTab && !isPrivate { onSessionStateDidChange?() }
        syncElasticMetrics(for: tabs[index])

        let incomingTab = tabs[index]
        deferredHiddenTabIDs.remove(incomingTab.tabID)
        standbyCaptureInFlightTabIDs.remove(incomingTab.tabID)
        warmBackgroundTabIDs.removeAll(where: { $0 == incomingTab.tabID })

        let warmSetBefore = Set(warmBackgroundTabIDs)
        for (idx, tab) in tabs.enumerated() {
            if tab.contentView.superview !== webContentHost {
                tab.attach(to: webContentHost)
            }
            let isActive = (idx == index)
            if isActive {
                if !tab.isNativeInternalPage && tabLoadErrors[tab.tabID] == nil {
                    let targetFrame = webContentHost.contentFrame
                    if tab.contentView.frame != targetFrame {
                        tab.contentView.frame = targetFrame
                    }
                    tab.contentView.needsLayout = true
                }
                setTabViewVisible(tab, visible: true)
                continue
            }
            // Background tab: keep visited, healthy web tabs warm in GPU memory behind the opaque divider
            // so switching back is an instant 0 ms z-order swap with zero re-rendering.
            let canStayWarm = !tab.isNativeInternalPage &&
                tabLoadErrors[tab.tabID] == nil &&
                maxWarmBackgroundTabs > 0 &&
                (tab.tabID == onScreenTabID || warmSetBefore.contains(tab.tabID)) &&
                tab.isSurfaceWarm
            if canStayWarm {
                touchWarmBackgroundTab(tab.tabID)
                setTabViewVisible(tab, visible: false, keepWarm: true)
            } else if !deferredHiddenTabIDs.contains(tab.tabID) {
                warmBackgroundTabIDs.removeAll(where: { $0 == tab.tabID })
                setTabViewVisible(tab, visible: false, keepWarm: false)
            }
        }
        trimWarmBackgroundTabsIfNeeded(limit: maxWarmBackgroundTabs)

        let tab = tabs[index]
        nativeVideoOverlay.setActiveTab(id: tab.tabID)
        websiteSettingsPopover.close()
        privacyPopover.close()
        privacySummaryWorkItem?.cancel()
        privacySummaryWorkItem = nil
        syncPageTopInset(for: tab)
        hideFindBar()
        let tabLoadError = tab.isNativeInternalPage ? nil : tabLoadErrors[tab.tabID]
        startPageView.isHidden = !tab.isStartPage
        historyPageView.isHidden = !tab.isHistoryPage
        inspectPageView.isHidden = !tab.isInspectPage
        if let tabLoadError {
            pageLoadErrorView.configure(error: tabLoadError)
            pageLoadErrorView.isHidden = false
            setTabViewVisible(tab, visible: false)
            swipeNavigationController.setActiveTargetView(pageLoadErrorView)
        } else {
            pageLoadErrorView.isHidden = true
            let targetView: NSView = tab.isStartPage ? startPageView : (tab.isHistoryPage ? historyPageView : (tab.isInspectPage ? inspectPageView : webContentHost))
            swipeNavigationController.setActiveTargetView(targetView)
        }
        if tab.isStartPage {
            startPageView.flushPendingUpdatesIfVisible()
        } else if tab.isHistoryPage {
            historyPageView.reloadIfVisible()
        } else if tab.isInspectPage {
            inspectPageView.setSection(tab.inspectPageSection, notifyOwner: false)
            inspectPageView.reloadIfVisible()
        }
        NavigationSnapshotStore.shared.prewarm(
            tabID: tab.tabID,
            entryIDs: [tab.previousNavigationEntryID, tab.nextNavigationEntryID]
        )
        // Apply the incoming tab's theme BEFORE refreshing the tab bar so the pre-animation
        // `CATransaction.flush()` inside `CompactTabAddressBar` never flashes 1 frame of the
        // outgoing tab's light/dark palette over the newly revealed page.
        if let _ = tabLoadError {
            let errColor = PageLoadErrorView.backdropColor
            chromeController.apply(sample: TopEdgeColorSample(color: errColor), animated: false)
            toolbarFrostView.apply(prefersLightInk: false, customVeilColor: errColor, animated: false)
        } else if tab.isStartPage {
            applyStartPageChrome(animated: false)
            if let win = window, let frView = win.firstResponder as? NSView, frView.isDescendant(of: webContentHost) {
                win.makeFirstResponder(win)
            }
        } else if tab.isHistoryPage {
            let histColor = historyPageView.effectiveTopColor
            chromeController.apply(sample: TopEdgeColorSample(color: histColor), animated: false)
            toolbarFrostView.apply(prefersLightInk: historyPageView.prefersDarkAppearance, customVeilColor: histColor, animated: false)
            if let win = window, let frView = win.firstResponder as? NSView, frView.isDescendant(of: webContentHost) {
                win.makeFirstResponder(win)
            }
        } else if tab.isInspectPage {
            let inspectColor = inspectPageView.effectiveTopColor
            chromeController.apply(sample: TopEdgeColorSample(color: inspectColor), animated: false)
            toolbarFrostView.apply(prefersLightInk: inspectPageView.prefersDarkAppearance, customVeilColor: inspectColor, animated: false)
            if let win = window, let frView = win.firstResponder as? NSView, frView.isDescendant(of: webContentHost) {
                win.makeFirstResponder(win)
            }
        } else {
            if let win = window, let frView = win.firstResponder as? NSView,
               frView.isDescendant(of: webContentHost),
               !frView.isDescendant(of: tab.contentView) {
                win.makeFirstResponder(findRenderWidgetHostView(in: tab.contentView) ?? win)
            }
            let fixedColor = resolvedFixedHeaderColor(for: tab)
            if let fixedColor {
                chromeController.apply(sample: TopEdgeColorSample(color: fixedColor), animated: false)
            } else if let cachedSample = tab.lastTopEdgeColorSample {
                chromeController.apply(sample: cachedSample, animated: false)
            } else if !engine.isRealChromium {
                scheduleMockTabColorSample(delay: 0.05)
            }
            if fixedColor == nil && engine.isRealChromium && !onScreenSampledTabIDs.contains(tab.tabID) {
                scheduleOnScreenColorResample(for: tab)
            }
            syncWebToolbarFrost(fixedColor: fixedColor, animated: false)
            // A tab coming back is covered by BrowserCore with the exact copy taken when it was last on screen
            // until it has repainted (no dissolve: blending a stale snapshot with the live page reads as ghosting).
            tabLastBackgroundedAt.removeValue(forKey: tab.tabID)
            tab.focusWebContent()
            if let reason = renderProcessGoneTabIDs[tab.tabID] {
                recoverTerminatedRenderer(of: tab, reason: reason)
            }
        }
        if let bannerTab = pageProblemBanner.tabID, bannerTab != tab.tabID {
            pageProblemBanner.dismiss()
        }
        tabSwitchOutgoingTabID = (onScreenTabID != tab.tabID) ? onScreenTabID : nil
        refreshToolbarUI(animatedTabBar: animatedTabBar)
        tabSwitchOutgoingTabID = nil
        // Order the active web tab frontmost AFTER `refreshToolbarUI` (whose tab bar update may perform
        // a pre-layout `CATransaction.flush()`), so the live page swap and the updated active tab pill
        // land on screen in the exact same single vsync frame.
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        let showActiveWebTab = !incomingTab.isNativeInternalPage && tabLoadErrors[incomingTab.tabID] == nil
        webContentHost.orderActiveTabFrontmost(showActiveWebTab ? incomingTab.contentView : nil)
        webContentHost.needsLayout = true
        CATransaction.commit()
        refreshPrivacyShieldUI()
    }

    private func detachOpenerLinks(forRemovedTabID removedID: String) -> String? {
        let openerID = tabOpenerID.removeValue(forKey: removedID)
        for (childID, parentID) in tabOpenerID where parentID == removedID {
            if let openerID, openerID != childID {
                tabOpenerID[childID] = openerID
            } else {
                tabOpenerID.removeValue(forKey: childID)
            }
        }
        return openerID
    }

    private func nextTabIndexAfterClosing(removedAt index: Int, openerID: String?) -> Int {
        if let openerID, let openerIndex = tabs.firstIndex(where: { $0.tabID == openerID }) {
            return openerIndex
        }
        return min(index, tabs.count - 1)
    }

    func closeTab(at index: Int, keepOverviewOpen: Bool = false) {
        guard index >= 0 && index < tabs.count else { return }
        tabHoverPreviewController.dismiss(animated: false)
        verticalTabRailView.dismissHoverPill()
        let wasActive = (index == activeTabIndex)
        let removed = tabs.remove(at: index)
        let downloadOnly = downloadHosts.values.contains { $0 === removed }
        if downloadOnly { removed.setTabActive(false) }
        selectedTabIDs.remove(removed.tabID)
        if selectedTabIDs.count <= 1 {
            selectedTabIDs.removeAll()
        }
        if selectionAnchorTabID == removed.tabID {
            selectionAnchorTabID = nil
        }
        linkOpenedTabIDs.remove(removed.tabID)
        let openerID = detachOpenerLinks(forRemovedTabID: removed.tabID)
        if isHTMLFullscreenActive, htmlFullscreenTabID == removed.tabID {
            setHTMLFullscreenActive(false, for: removed, toggleWindowIfNeeded: true)
        }
        if htmlFullscreenPlaceholderTabID == removed.tabID {
            removeHTMLFullscreenBrowserPlaceholder(animated: false)
        }
        if navigationTransitionCoordinator.activeTabID == removed.tabID {
            navigationTransitionCoordinator.cancelImmediately()
        }
        if deferredRevealWebToolbarSyncTabID == removed.tabID {
            deferredRevealWebToolbarSyncTabID = nil
        }
        nativeVideoOverlay.clearTab(id: removed.tabID)
        tabLoadErrors.removeValue(forKey: removed.tabID)
        renderProcessGoneTabIDs.removeValue(forKey: removed.tabID)
        lastCrashRecoveryAt.removeValue(forKey: removed.tabID)
        userTerminatedRendererTabIDs.remove(removed.tabID)
        lastDeliveredFaviconKey.removeValue(forKey: removed.tabID)
        pageProblemBanner.dismiss(tabID: removed.tabID)
        tabLastActiveAt.removeValue(forKey: removed.tabID)
        tabLastBackgroundedAt.removeValue(forKey: removed.tabID)
        warmBackgroundTabIDs.removeAll(where: { $0 == removed.tabID })
        deferredHiddenTabIDs.remove(removed.tabID)
        standbyCaptureInFlightTabIDs.remove(removed.tabID)
        reloadingErrorTabIDs.remove(removed.tabID)
        let wasPinned = pinnedTabIDs.contains(removed.tabID)
        NavigationSnapshotStore.shared.removeTab(removed.tabID)
        pinnedTabIDs.remove(removed.tabID)
        PrivacyReportStore.shared.removeTabStats(forTabID: removed.tabID)
        if !downloadOnly, !isPrivate, let url = removed.currentURL, !removed.isStartPage, url.isWebURL {
            closedTabURLs.append(url)
            closedTabMeta.append((index: index, wasPinned: wasPinned, title: removed.title))
            lastTabClosedAt = CFAbsoluteTimeGetCurrent()
            if closedTabURLs.count > 50 {
                let drop = closedTabURLs.count - 50
                closedTabURLs.removeFirst(drop)
                if closedTabMeta.count >= drop { closedTabMeta.removeFirst(drop) }
            }
            syncStartPageRecentlyClosedTabs()
        }
        if let win = window, let frView = win.firstResponder as? NSView, frView.isDescendant(of: removed.contentView) {
            win.makeFirstResponder(win)
        }
        pruneOrphanedTabSnapshots()

        if tabs.isEmpty {
            if !downloadOnly { removed.closeTab() }
            window?.close()
            return
        }
        if keepOverviewOpen {
            if wasActive {
                let nextIndex = nextTabIndexAfterClosing(removedAt: index, openerID: openerID)
                selectTab(at: nextIndex, skipOverviewClose: true)
            } else {
                if index < activeTabIndex {
                    activeTabIndex -= 1
                }
                refreshToolbarUI(animatedTabBar: true)
            }
            if !downloadOnly { removed.closeTab() }
            return
        }
        if !wasActive {
            if index < activeTabIndex {
                activeTabIndex -= 1
            }
            refreshToolbarUI(animatedTabBar: true)
            if !downloadOnly { removed.closeTab() }
            return
        }
        // Switch to the surviving tab BEFORE tearing down the closed tab's Chromium view so there is
        // never a 1-frame blank/white flash between removing the old WebView and revealing the next tab.
        let nextIndex = nextTabIndexAfterClosing(removedAt: index, openerID: openerID)
        selectTab(at: nextIndex)
        // Tearing the closed tab's Chromium view down stalls the main thread for ~50 ms and can commit a
        // half-updated frame (a blank page) before the revealed tab is on screen. Let the switch reach the
        // screen first; the closed tab sits behind the occluder until then.
        if !downloadOnly {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) {
                removed.closeTab()
            }
        }
        if !isPrivate { onSessionStateDidChange?() }
    }

    func closeActiveTab() {
        if selectedTabIDs.count > 1 {
            closeSelectedTabs()
            return
        }
        if tabOverviewView.isPresented, !tabOverviewView.isTransitioning, tabs.count > 1, let id = activeTab?.tabID {
            tabOverviewView.onCloseTab?(id)
            return
        }
        closeTab(at: activeTabIndex)
    }

    func handleModifyTabSelection(tabID: String, modifiers: NSEvent.ModifierFlags) {
        guard let clickedIdx = tabs.firstIndex(where: { $0.tabID == tabID }), tabs.count >= 2 else { return }
        if modifiers.contains(.shift) {
            let anchorIdx = selectionAnchorTabID.flatMap { aid in tabs.firstIndex(where: { $0.tabID == aid }) } ?? activeTabIndex
            let lo = min(anchorIdx, clickedIdx)
            let hi = max(anchorIdx, clickedIdx)
            let rangeIDs = Set(tabs[lo...hi].map(\.tabID))
            selectedTabIDs = rangeIDs.count > 1 ? rangeIDs : []
        } else if modifiers.contains(.command) {
            if selectedTabIDs.isEmpty, let activeID = activeTab?.tabID {
                selectedTabIDs.insert(activeID)
            }
            if selectedTabIDs.contains(tabID) {
                if selectedTabIDs.count > 1 {
                    selectedTabIDs.remove(tabID)
                    if activeTab?.tabID == tabID,
                       let nextIdx = tabs.firstIndex(where: { selectedTabIDs.contains($0.tabID) }) {
                        let preserved = selectedTabIDs
                        let anchor = selectionAnchorTabID
                        selectTab(at: nextIdx, animatedTabBar: false)
                        selectedTabIDs = preserved.count > 1 ? preserved : []
                        selectionAnchorTabID = anchor
                    }
                }
            } else {
                selectedTabIDs.insert(tabID)
                selectionAnchorTabID = tabID
            }
            if selectedTabIDs.count <= 1 {
                selectedTabIDs.removeAll()
                selectionAnchorTabID = activeTab?.tabID
            }
        }
        refreshToolbarUI(animatedTabBar: false)
    }

    func clearMultiTabSelection() {
        guard !selectedTabIDs.isEmpty else { return }
        selectedTabIDs.removeAll()
        selectionAnchorTabID = activeTab?.tabID
        refreshToolbarUI(animatedTabBar: false)
    }

    private func orderedSelectedTabIndices() -> [Int] {
        guard selectedTabIDs.count > 1 else {
            return (activeTabIndex >= 0 && activeTabIndex < tabs.count) ? [activeTabIndex] : []
        }
        return tabs.enumerated().compactMap { idx, tab in
            selectedTabIDs.contains(tab.tabID) ? idx : nil
        }
    }

    private func closeSelectedTabs() {
        let indices = orderedSelectedTabIndices()
        guard !indices.isEmpty else { return }
        selectedTabIDs.removeAll()
        selectionAnchorTabID = nil
        for idx in indices.reversed() where idx < tabs.count {
            closeTab(at: idx)
        }
    }

    func reorderTabs(matchingOrder orderedIDs: [String]) {
        guard orderedIDs.count == tabs.count, Set(orderedIDs).count == orderedIDs.count else { return }
        let currentActiveID = activeTab?.tabID
        let byID = Dictionary(uniqueKeysWithValues: tabs.map { ($0.tabID, $0) })
        let reordered = orderedIDs.compactMap { byID[$0] }
        guard reordered.count == tabs.count else { return }
        tabs = reordered
        if let currentActiveID, let newIdx = tabs.firstIndex(where: { $0.tabID == currentActiveID }) {
            activeTabIndex = newIdx
        }
        refreshToolbarUI()
        if !isPrivate { onSessionStateDidChange?() }
    }

    // MARK: - 1:1 macOS 27 Safari Tab Drag-and-Drop & Cross-Window Reparenting

    private func beginTabTearOff(
        tabID: String,
        pillRectInScreen: NSRect,
        cursorOffsetInPill: NSPoint,
        mouseScreen: NSPoint
    ) {
        guard let idx = tabs.firstIndex(where: { $0.tabID == tabID }),
              let win = window else { return }
        let tab = tabs[idx]
        let isActive = (idx == activeTabIndex)
        let isSingleTab = (tabs.count == 1)

        dismissAddressBarPopover()
        extensionPopoverController.close()

        let liveSurface = tab.isStartPage ? nil : tab.currentFrameSurface
        let hasOtherWindows = (NSApp.delegate as? AppDelegate)?.hasOtherCompatibleWindow(besides: self) ?? false

        let initialSnap: NSImage?
        if tab.isStartPage {
            initialSnap = captureStartPageSnapshot(allowCached: true)
        } else if liveSurface != nil {
            initialSnap = nil
        } else {
            initialSnap = captureCurrentDisplaySnapshot(for: tab) ?? tab.cachedSnapshot
        }

        let displayDomain: String
        if tab.currentURL?.scheme == "chrome-extension" && !tab.title.isEmpty {
            displayDomain = tab.title
        } else {
            displayDomain = URLInputNormalizer.displayDomain(for: tab.currentURL)
        }

        let visualSnapshot = TabDragVisualSnapshot(
            tabID: tab.tabID,
            title: tab.title,
            displayDomain: displayDomain,
            url: tab.currentURL,
            favicon: tab.favicon,
            pageSnapshot: initialSnap,
            isActiveTab: isActive,
            isStartPage: tab.isStartPage,
            isPrivate: isPrivate,
            isSingleTabSourceWindow: isSingleTab,
            theme: chromeController.currentTheme,
            initialPillRectInScreen: pillRectInScreen,
            cursorOffsetInPill: cursorOffsetInPill,
            sourceWindowSize: win.frame.size,
            liveFrameSurface: liveSurface,
            hasOtherCompatibleWindows: hasOtherWindows
        )

        let liveProvider: ((@escaping (NSImage?) -> Void) -> Void)? = (tab.isStartPage || liveSurface != nil || (isSingleTab && !hasOtherWindows && initialSnap != nil))
            ? nil
            : { [weak tab] completion in
                tab?.captureSnapshot(completion: completion)
            }

        SafariTabDragCoordinator.shared.runTearOffSession(
            from: self,
            snapshot: visualSnapshot,
            initialMouseScreen: mouseScreen,
            liveSnapshotProvider: liveProvider
        )
    }

    func setTearOffHiddenTab(id: String?) {
        if let id {
            if let draggedIdx = tabs.firstIndex(where: { $0.tabID == id }),
               draggedIdx == activeTabIndex,
               tabs.count > 1 {
                preTearOffActiveTabID = id
                // Immediately promote adjacent tab in source window (1:1 macOS 27 Safari)
                let fallbackIdx = (draggedIdx + 1 < tabs.count) ? (draggedIdx + 1) : (draggedIdx - 1)
                tabAddressBar.setTearOffHiddenTab(id: id, animated: false)
                separateTabStripView.setTearOffHiddenTab(id: id, animated: false)
                verticalTabRailView.setTearOffHiddenTab(id: id, animated: false)
                selectTab(at: fallbackIdx, animatedTabBar: true)
                return
            }
            tabAddressBar.setTearOffHiddenTab(id: id, animated: true)
            separateTabStripView.setTearOffHiddenTab(id: id, animated: true)
            verticalTabRailView.setTearOffHiddenTab(id: id, animated: true)
        } else {
            let restoreID = preTearOffActiveTabID
            preTearOffActiveTabID = nil
            tabAddressBar.setTearOffHiddenTab(id: nil, animated: true)
            separateTabStripView.setTearOffHiddenTab(id: nil, animated: true)
            verticalTabRailView.setTearOffHiddenTab(id: nil, animated: true)
            if let restoreID, let idx = tabs.firstIndex(where: { $0.tabID == restoreID }) {
                selectTab(at: idx, animatedTabBar: false)
            }
        }
    }

    private var isAnyTabDragActive: Bool {
        tabAddressBar.isTabDragActive || separateTabStripView.isTabDragActive || verticalTabRailView.isTabDragActive
    }

    private func isPointInAnyTabTrack(_ ptInWindow: NSPoint) -> Bool {
        if tabAddressBar.isPointInTabTrack(ptInWindow) { return true }
        if !separateTabStripView.isHidden && separateTabStripView.isPointInTabTrack(ptInWindow) { return true }
        if !verticalTabRailView.isHidden && verticalTabRailView.isPointInTabTrack(ptInWindow) { return true }
        return false
    }

    private func tabIDAtWindowPoint(_ ptInWindow: NSPoint) -> String? {
        if !separateTabStripView.isHidden, let id = separateTabStripView.tabID(atWindowPoint: ptInWindow) { return id }
        if !verticalTabRailView.isHidden, let id = verticalTabRailView.tabID(atWindowPoint: ptInWindow) { return id }
        return tabAddressBar.tabID(atWindowPoint: ptInWindow)
    }

    func setSingleTabTearOffGhosted(_ ghosted: Bool) {
        guard let win = window else { return }
        win.ignoresMouseEvents = ghosted
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.16
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            win.animator().alphaValue = ghosted ? 0.0 : 1.0
        }
    }

    func tabBarDropTarget(
        atScreenPoint screenPoint: NSPoint,
        draggedTabID: String,
        extraVerticalHysteresis: CGFloat = 0.0
    ) -> TabBarDropTarget? {
        let hit: (insertionIndex: Int, slotRectInScreen: NSRect)?
        if !verticalTabRailView.isHidden {
            hit = verticalTabRailView.dropHitTest(
                atScreenPoint: screenPoint,
                extraVerticalHysteresis: extraVerticalHysteresis
            ) ?? tabAddressBar.dropHitTest(
                atScreenPoint: screenPoint,
                extraVerticalHysteresis: extraVerticalHysteresis
            )
        } else if !separateTabStripView.isHidden {
            hit = separateTabStripView.dropHitTest(
                atScreenPoint: screenPoint,
                extraVerticalHysteresis: extraVerticalHysteresis
            )
        } else {
            hit = tabAddressBar.dropHitTest(
                atScreenPoint: screenPoint,
                extraVerticalHysteresis: extraVerticalHysteresis
            )
        }
        guard let hit else { return nil }
        return TabBarDropTarget(
            windowController: self,
            insertionIndex: hit.insertionIndex,
            slotRectInScreen: hit.slotRectInScreen,
            theme: chromeController.currentTheme
        )
    }

    func updateExternalTabDropPlaceholder(tabID: String, insertionIndex: Int) {
        if !verticalTabRailView.isHidden {
            verticalTabRailView.updateExternalDropPlaceholder(tabID: tabID, insertionIndex: insertionIndex)
        } else if !separateTabStripView.isHidden {
            separateTabStripView.updateExternalDropPlaceholder(tabID: tabID, insertionIndex: insertionIndex)
        } else {
            tabAddressBar.updateExternalDropPlaceholder(tabID: tabID, insertionIndex: insertionIndex)
        }
    }

    func clearExternalTabDropPlaceholder(animated: Bool = true) {
        tabAddressBar.clearExternalTabDropPlaceholder(animated: animated)
        separateTabStripView.clearExternalTabDropPlaceholder(animated: animated)
        verticalTabRailView.clearExternalTabDropPlaceholder(animated: animated)
    }

    func resolvedExternalDropSlotRectInScreen() -> NSRect? {
        if !verticalTabRailView.isHidden, let r = verticalTabRailView.resolvedDropSlotRectInScreen() { return r }
        if !separateTabStripView.isHidden, let r = separateTabStripView.resolvedDropSlotRectInScreen() { return r }
        return tabAddressBar.resolvedDropSlotRectInScreen()
    }

    func screenRectForTabOrDefault(tabID: String, fallback: NSRect) -> NSRect {
        let rect: NSRect
        if !verticalTabRailView.isHidden, let r = verticalTabRailView.screenRectForTab(id: tabID), r.width > 10 {
            rect = r
        } else if !separateTabStripView.isHidden, let r = separateTabStripView.screenRectForTab(id: tabID), r.width > 10 {
            rect = r
        } else {
            rect = tabAddressBar.screenRectForTab(id: tabID) ?? fallback
        }
        return rect.width > 10 ? rect : fallback
    }

    func commitSameWindowTabDrop(tabID: String, insertionIndex: Int) {
        preTearOffActiveTabID = nil
        tabAddressBar.setTearOffHiddenTab(id: nil, animated: false)
        separateTabStripView.setTearOffHiddenTab(id: nil, animated: false)
        verticalTabRailView.setTearOffHiddenTab(id: nil, animated: false)
        guard let oldIdx = tabs.firstIndex(where: { $0.tabID == tabID }) else {
            refreshToolbarUI(animatedTabBar: false)
            return
        }
        let moved = tabs.remove(at: oldIdx)
        let clamped = max(0, min(tabs.count, insertionIndex))
        tabs.insert(moved, at: clamped)
        selectTab(at: clamped, animatedTabBar: false)
    }

    /// Detaches a live tab from this window without destroying Chromium WebContents (closes source window if it became empty).
    func detachTabForTransfer(tabID: String) -> DetachedTabTransfer? {
        guard let idx = tabs.firstIndex(where: { $0.tabID == tabID }) else { return nil }
        let wasActive = (idx == activeTabIndex)
        let currentActiveID = activeTab?.tabID
        preTearOffActiveTabID = nil
        let tab = tabs.remove(at: idx)
        warmBackgroundTabIDs.removeAll(where: { $0 == tabID })
        deferredHiddenTabIDs.remove(tabID)
        standbyCaptureInFlightTabIDs.remove(tabID)
        linkOpenedTabIDs.remove(tabID)
        _ = detachOpenerLinks(forRemovedTabID: tabID)
        tab.delegate = nil
        tab.detachFromParentView()

        let loadErr = tabLoadErrors.removeValue(forKey: tabID)
        let currentTheme = chromeController.currentTheme

        tabAddressBar.setTearOffHiddenTab(id: nil, animated: false)
        tabAddressBar.clearExternalTabDropPlaceholder(animated: false)
        separateTabStripView.setTearOffHiddenTab(id: nil, animated: false)
        separateTabStripView.clearExternalTabDropPlaceholder(animated: false)
        verticalTabRailView.setTearOffHiddenTab(id: nil, animated: false)
        verticalTabRailView.clearExternalTabDropPlaceholder(animated: false)

        if tabs.isEmpty {
            window?.orderOut(nil)
            window?.close()
        } else if !wasActive, let currentActiveID, let keptIdx = tabs.firstIndex(where: { $0.tabID == currentActiveID }) {
            // Adjacent tab was already promoted cleanly when tear-off began — just sync index without re-animating!
            activeTabIndex = keptIdx
            refreshToolbarUI(animatedTabBar: false)
        } else {
            let nextIndex = min(idx, tabs.count - 1)
            selectTab(at: nextIndex, animatedTabBar: true)
        }

        return DetachedTabTransfer(
            tab: tab,
            loadError: loadErr,
            theme: currentTheme
        )
    }

    /// Adopts a live detached tab at `insertionIndex` in this window without reloading Chromium WebContents.
    func acceptTransferredTab(
        _ transfer: DetachedTabTransfer,
        atIndex insertionIndex: Int,
        activate: Bool = true,
        animatedTabBar: Bool? = false
    ) {
        let tab = transfer.tab
        tab.delegate = self
        tab.attach(to: webContentHost)

        let clamped = max(0, min(tabs.count, insertionIndex))
        tabs.insert(tab, at: clamped)
        // Inserting before the active tab shifts it right; keep the selection on the same tab.
        if !tabs.isEmpty, clamped <= activeTabIndex, tabs.count > 1 { activeTabIndex += 1 }
        if let err = transfer.loadError {
            tabLoadErrors[tab.tabID] = err
        }

        if activate {
            selectTab(at: clamped, animatedTabBar: animatedTabBar)
            updateStartPageVisibility()
            if !tab.isStartPage && tabLoadErrors[tab.tabID] == nil {
                if let sample = tab.lastTopEdgeColorSample {
                    chromeController.apply(sample: sample, animated: false)
                } else {
                    chromeController.apply(sample: TopEdgeColorSample(color: transfer.theme.sampledColor), animated: false)
                }
            }
        } else {
            setTabViewVisible(tab, visible: false)
            refreshToolbarUI(animatedTabBar: animatedTabBar)
        refreshPrivacyShieldUI()
        }
    }

    func reopenLastClosedTab() {
        guard let url = closedTabURLs.popLast() else { return }
        let meta = closedTabMeta.popLast()
        syncStartPageRecentlyClosedTabs()
        createNewTab(url: url, activate: true, atIndex: meta?.index, pinned: meta?.wasPinned ?? false)
    }

    func cycleNextTab() {
        guard tabs.count > 1 else { return }
        selectTab(at: (activeTabIndex + 1) % tabs.count)
    }

    func cyclePreviousTab() {
        guard tabs.count > 1 else { return }
        selectTab(at: (activeTabIndex - 1 + tabs.count) % tabs.count)
    }

    func focusAddressBar() {
        extensionPopoverController.close()
        tabAddressBar.focusAddressBar()
    }
    private func performReload(for tab: BrowserTabEngine, ignoringCache: Bool = false) {
        if tab === activeTab, let error = tabLoadErrors[tab.tabID], error.errorCode == -302,
           SXBrowserTab.promptForExternalURL(error.failedURL, in: window) { return }
        visuallyReadyTabIDs.remove(tab.tabID)
        resetTabPrivacyStatsBeforeReload(for: tab)
        refreshPrivacyShieldUI()
        if tab === activeTab {
            tabAddressBar.beginImmediateReloadFeedback(forTabID: tab.tabID)
        }
        if let err = tabLoadErrors[tab.tabID] {
            reloadingErrorTabIDs.insert(tab.tabID)
            tab.loadURL(err.failedURL)
        } else if ignoringCache {
            tab.reloadIgnoringCache()
        } else {
            tab.reload()
        }
    }

    func reloadActiveTab() {
        extensionPopoverController.close()
        if selectedTabIDs.count > 1 {
            for idx in orderedSelectedTabIndices() where idx < tabs.count {
                let tab = tabs[idx]
                visuallyReadyTabIDs.remove(tab.tabID)
                performReload(for: tab, ignoringCache: false)
            }
            return
        }
        if let tab = activeTab {
            visuallyReadyTabIDs.remove(tab.tabID)
            performReload(for: tab, ignoringCache: false)
        }
    }

    func reloadActiveTabIgnoringCache() {
        extensionPopoverController.close()
        if let tab = activeTab {
            visuallyReadyTabIDs.remove(tab.tabID)
            performReload(for: tab, ignoringCache: true)
        }
    }

    func navigateBack() { navigateBackInActiveTab() }
    func navigateForward() { navigateForwardInActiveTab() }

    func selectTabShortcut(tag: Int) {
        guard !tabs.isEmpty else { return }
        if tag == 8 { // ⌘9 selects the last tab
            selectTab(at: tabs.count - 1)
        } else if tag >= 0 && tag < tabs.count {
            selectTab(at: tag)
        }
    }

    func showFindBar() {
        guard let tab = activeTab, !tab.isStartPage else { return }
        findBarView.apply(isDark: chromeController.currentTheme.prefersLightInk)
        let wasHidden = !isFindBarVisible || findBarView.isHidden
        isFindBarVisible = true
        findBarView.isHidden = false
        if !favoritesBarView.isHidden {
            favoritesBarView.apply(theme: chromeController.currentTheme, isStartPage: activeTab?.isStartPage == true, hasFindBarBelow: true)
        }
        if wasHidden {
            let targetH = SafariMetrics.findBannerHeight
            let animate = !MotionPreference.reduced && (window?.isVisible == true)
            let stripBefore = chromeRowsAboveFindBar
            let totalExtra = stripBefore + targetH + notifyMeRowHeight + pageProblemRowHeight
            findBarAnimToken += 1
            let tok = findBarAnimToken

            CATransaction.begin()
            CATransaction.setDisableActions(true)
            findBarHeightConstraint?.constant = targetH
            tabOverviewTopConstraint?.constant = SafariMetrics.toolbarHeight + totalExtra
            webViewportScrollerTopConstraint?.constant = SafariMetrics.toolbarHeight + totalExtra
            findBarView.resetSlideTransform()
            mainPaneView.layoutSubtreeIfNeeded()
            CATransaction.commit()

            tabOverviewView.toolbarTopInsetPoints = SafariMetrics.toolbarHeight + totalExtra
            startPageView.setExtraTopInset(totalExtra, animated: animate)

            if animate, let layer = findBarView.slideContentLayer {
                let startT = CATransform3DMakeTranslation(0.0, targetH, 0.0)
                let slide = CABasicAnimation(keyPath: "transform")
                slide.preferFullRefreshRate()
                slide.fromValue = NSValue(caTransform3D: startT)
                slide.toValue = NSValue(caTransform3D: CATransform3DIdentity)
                slide.duration = SafariMetrics.findBarShowDuration
                slide.timingFunction = CAMediaTimingFunction(controlPoints: 0.22, 1.0, 0.36, 1.0)
                let fade = CABasicAnimation(keyPath: "opacity")
                fade.preferFullRefreshRate()
                fade.fromValue = 0.0
                fade.toValue = 1.0
                fade.duration = SafariMetrics.findBarShowDuration * 0.70
                fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
                CATransaction.begin()
                CATransaction.setCompletionBlock { [weak self] in
                    guard let self, self.findBarAnimToken == tok, self.isFindBarVisible else { return }
                    self.syncAndRedrawTabsAfterLayoutChange()
                    // Exact Safari 27.3 (`24_findbar_show.png` #041 -> #047): focus search field as slide lands
                    // so macOS never renders a detached blue focus ring ahead of the sliding bar.
                    self.findBarView.focusSearchField()
                }
                layer.transform = CATransform3DIdentity
                layer.opacity = 1.0
                layer.add(slide, forKey: "findBannerSlideY")
                layer.add(fade, forKey: "findBannerFade")
                CATransaction.commit()
            } else {
                syncAndRedrawTabsAfterLayoutChange()
                findBarView.focusSearchField()
            }
        } else {
            findBarView.focusSearchField()
        }
        let q = findBarView.queryText
        if !q.isEmpty {
            tab.findText(q, forward: true, matchCase: false, findNext: false)
        }
    }

    func findNextMatch() {
        if !isFindBarVisible || findBarView.isHidden {
            showFindBar()
            return
        }
        let q = findBarView.queryText
        if !q.isEmpty {
            activeTab?.findText(q, forward: true, matchCase: false, findNext: true)
        }
    }

    func findPreviousMatch() {
        if !isFindBarVisible || findBarView.isHidden {
            showFindBar()
            return
        }
        let q = findBarView.queryText
        if !q.isEmpty {
            activeTab?.findText(q, forward: false, matchCase: false, findNext: true)
        }
    }

    func hideFindBar() {
        guard isFindBarVisible || !findBarView.isHidden else { return }
        isFindBarVisible = false
        if !favoritesBarView.isHidden {
            favoritesBarView.apply(theme: chromeController.currentTheme, isStartPage: activeTab?.isStartPage == true, hasFindBarBelow: false)
        }
        activeTab?.stopFinding(clearSelection: true)
        activeTab?.focusWebContent()
        let stripAfter = chromeRowsAboveFindBar + notifyMeRowHeight + pageProblemRowHeight
        let animate = !MotionPreference.reduced && (window?.isVisible == true)
        findBarAnimToken += 1
        let tok = findBarAnimToken
        tabOverviewView.toolbarTopInsetPoints = SafariMetrics.toolbarHeight + stripAfter
        startPageView.setExtraTopInset(stripAfter, animated: animate)
        if animate, let layer = findBarView.slideContentLayer {
            let endT = CATransform3DMakeTranslation(0.0, SafariMetrics.findBannerHeight, 0.0)
            let slide = CABasicAnimation(keyPath: "transform")
            slide.preferFullRefreshRate()
            slide.fromValue = NSValue(caTransform3D: layer.presentation()?.transform ?? CATransform3DIdentity)
            slide.toValue = NSValue(caTransform3D: endT)
            slide.duration = SafariMetrics.findBarHideDuration
            slide.timingFunction = CAMediaTimingFunction(controlPoints: 0.40, 0.0, 0.20, 1.0)
            let fade = CABasicAnimation(keyPath: "opacity")
            fade.preferFullRefreshRate()
            fade.fromValue = layer.presentation()?.opacity ?? 1.0
            fade.toValue = 0.0
            fade.duration = SafariMetrics.findBarHideDuration * 0.85
            fade.timingFunction = CAMediaTimingFunction(name: .easeIn)
            CATransaction.begin()
            CATransaction.setCompletionBlock { [weak self] in
                guard let self, self.findBarAnimToken == tok, !self.isFindBarVisible else { return }
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                self.findBarView.resetSlideTransform()
                self.findBarView.isHidden = true
                self.findBarHeightConstraint?.constant = 0.0
                self.tabOverviewTopConstraint?.constant = SafariMetrics.toolbarHeight + stripAfter
                self.webViewportScrollerTopConstraint?.constant = SafariMetrics.toolbarHeight + stripAfter
                self.mainPaneView.layoutSubtreeIfNeeded()
                CATransaction.commit()
                self.syncAndRedrawTabsAfterLayoutChange()
            }
            layer.transform = endT
            layer.opacity = 0.0
            layer.add(slide, forKey: "findBannerSlideY")
            layer.add(fade, forKey: "findBannerFade")
            CATransaction.commit()
        } else {
            findBarView.resetSlideTransform()
            findBarHeightConstraint?.constant = 0.0
            tabOverviewTopConstraint?.constant = SafariMetrics.toolbarHeight + stripAfter
            webViewportScrollerTopConstraint?.constant = SafariMetrics.toolbarHeight + stripAfter
            findBarView.isHidden = true
            mainPaneView.layoutSubtreeIfNeeded()
            syncAndRedrawTabsAfterLayoutChange()
        }
    }

    func copyCurrentPageURL() {
        guard let urlStr = activeWebPageURLString, !urlStr.isEmpty else { return }
        let pb = NSPasteboard.general
        pb.clearContents()
        pb.setString(urlStr, forType: .string)
    }

    func goToHomepage() {
        let target = BrowserSettings.shared.homepageURL ?? URL(string: "safarium://start")!
        navigateActiveTab(to: target)
    }

    func bookmarkCurrentPage() {
        guard let tab = activeTab,
              !tab.isStartPage,
              let url = tab.currentURL,
              url.isWebURL else { return }
        let title = tab.title.trimmingCharacters(in: .whitespacesAndNewlines)
        let entry = AssetLoader.BookmarkEntry(
            id: UUID().uuidString,
            title: title.isEmpty ? URLInputNormalizer.displayDomain(for: url) : title,
            url: url.absoluteString,
            color: nil
        )
        _ = AssetLoader.shared.mergeImportedFavorites([entry], prepend: false)
    }

    func bookmarkAllOpenTabs() {
        let entries: [AssetLoader.BookmarkEntry] = tabs.compactMap { tab in
            guard !tab.isStartPage,
                  let url = tab.currentURL,
                  url.isWebURL else { return nil }
            let title = tab.title.trimmingCharacters(in: .whitespacesAndNewlines)
            return AssetLoader.BookmarkEntry(
                id: UUID().uuidString,
                title: title.isEmpty ? URLInputNormalizer.displayDomain(for: url) : title,
                url: url.absoluteString,
                color: nil
            )
        }
        guard !entries.isEmpty else { return }
        _ = AssetLoader.shared.mergeImportedFavorites(entries, prepend: false)
    }

    func addCurrentPageToReadingList() {
        guard let tab = activeTab,
              !tab.isStartPage,
              let url = tab.currentURL,
              url.isWebURL else { return }
        let title = tab.title.trimmingCharacters(in: .whitespacesAndNewlines)
        let item = AssetLoader.ReadingListItem(
            id: UUID().uuidString,
            title: title.isEmpty ? URLInputNormalizer.displayDomain(for: url) : title,
            url: url.absoluteString,
            addedAt: Date()
        )
        _ = AssetLoader.shared.mergeImportedReadingList([item])
    }

    func addOpenTabsToReadingList() {
        let items: [AssetLoader.ReadingListItem] = tabs.compactMap { tab in
            guard !tab.isStartPage,
                  let url = tab.currentURL,
                  url.isWebURL else { return nil }
            let title = tab.title.trimmingCharacters(in: .whitespacesAndNewlines)
            return AssetLoader.ReadingListItem(
                id: UUID().uuidString,
                title: title.isEmpty ? URLInputNormalizer.displayDomain(for: url) : title,
                url: url.absoluteString,
                addedAt: Date()
            )
        }
        guard !items.isEmpty else { return }
        _ = AssetLoader.shared.mergeImportedReadingList(items)
    }

    func showStartPageInActiveTab() {
        navigateActiveTab(to: URL(string: "safarium://start")!)
    }

    func openURLInActiveOrNewTab(_ url: URL, newTab: Bool = false) {
        openURL(url, inTabID: nil, newTab: newTab)
    }

    func openURL(_ url: URL, inTabID targetTabID: String?, newTab: Bool = false, activateNewTab: Bool? = nil) {
        if let targetTabID {
            guard tabs.contains(where: { $0.tabID == targetTabID }) else { return }
            if newTab {
                createNewTab(url: url, activate: false)
            } else {
                navigateTab(targetTabID, to: url)
            }
        } else if newTab || tabs.isEmpty {
            let shouldActivate = tabs.isEmpty || (activateNewTab ?? true)
            createNewTab(url: url, activate: shouldActivate)
        } else {
            navigateActiveTab(to: url)
        }
    }

    func openLocalFileDialog() {
        let panel = NSOpenPanel()
        panel.title = "Open File in \(BrowserSettings.shared.effectiveAppDisplayName)"
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        guard let win = window else { return }
        panel.beginSheetModal(for: win) { [weak self] response in
            guard let self, response == .OK, let url = panel.url else { return }
            self.createNewTab(url: url, activate: true)
        }
    }

    var canShareActiveTab: Bool {
        guard !tabOverviewView.isPresented, !isOverviewToolbarActive, !overviewOpenTarget,
              let tab = activeTab, !tab.isNativeInternalPage, tab.currentURL != nil else {
            return false
        }
        return true
    }

    func shareActivePageFromMenu() {
        guard canShareActiveTab else { return }
        showShareMenu()
    }

    func printActiveTab() {
        guard let tab = activeTab, !tab.isStartPage else { return }
        tab.printPage()
    }

    func saveActiveTab() {
        extensionPopoverController.close()
        dismissAddressBarPopover()
        pageMenuPopover.close()
        guard let tab = activeTab,
              !tab.isNativeInternalPage,
              tabLoadErrors[tab.tabID] == nil else {
            return
        }
        tab.savePageWithPanel(for: window, completion: nil)
    }

    func exportActiveTabAsPDF() {
        guard let tab = activeTab, !tab.isStartPage, let win = window else { return }
        let panel = NSSavePanel()
        panel.title = "Export as PDF"
        let rawName = tab.title.trimmingCharacters(in: .whitespacesAndNewlines)
        let safeName = (rawName.isEmpty ? activeTabDomain() : rawName)
            .replacingOccurrences(of: "/", with: "-")
            .replacingOccurrences(of: ":", with: "-")
        panel.nameFieldStringValue = "\(safeName.isEmpty ? "Page" : safeName).pdf"
        panel.allowedContentTypes = [.pdf]
        panel.beginSheetModal(for: win) { response in
            guard response == .OK, let url = panel.url else { return }
            tab.exportToPDF(atPath: url.path) { _ in }
        }
    }

    func viewSourceOfActiveTab() {
        guard let urlStr = activeWebPageURLString,
              urlStr.hasPrefix("http://") || urlStr.hasPrefix("https://"),
              let srcURL = URL(string: "view-source:\(urlStr)") else { return }
        createNewTab(url: srcURL, activate: true)
    }

    func duplicateActiveTab() {
        let target = activeTab?.currentURL ?? URL(string: "safarium://start")!
        createNewTab(url: target, activate: true)
    }

    func moveActiveTabToNewWindow() {
        guard tabs.count > 1,
              let tab = activeTab,
              let win = window,
              let appDelegate = NSApp.delegate as? AppDelegate,
              let transfer = detachTabForTransfer(tabID: tab.tabID) else { return }
        let nextFrame = win.frame.offsetBy(dx: 28, dy: -28)
        appDelegate.openWindow(withTransferredTab: transfer, frame: nextFrame, isPrivate: isPrivate)
    }

    // MARK: - Native Safari Tab Context Menu

    private func buildTabContextMenu(forTabAt index: Int) -> NSMenu {
        let tab = tabs[index]
        let isActiveTab = (index == activeTabIndex)
        let isWebURL: Bool = {
            guard let u = tab.currentURL, !tab.isNativeInternalPage else { return false }
            return u.isWebURL
        }()
        let isPinned = pinnedTabIDs.contains(tab.tabID)
        contextMenuTabID = tab.tabID

        let menu = NSMenu(title: "Tab")
        menu.autoenablesItems = false

        func addItem(_ title: String, action: Selector, symbol: String? = nil, enabled: Bool = true) {
            let item = NSMenuItem(title: title, action: action, keyEquivalent: "")
            item.target = self
            item.isEnabled = enabled
            if let symbol {
                item.image = AssetLoader.shared.symbol(named: symbol, pointSize: 13.0, weight: .regular)
            }
            menu.addItem(item)
        }

        // Multi-tab selection context menu when right-clicking any selected tab
        if selectedTabIDs.count > 1 && selectedTabIDs.contains(tab.tabID) {
            let selIndices = orderedSelectedTabIndices()
            let n = selIndices.count
            let selTabs = selIndices.map { tabs[$0] }
            let allPinned = selTabs.allSatisfy { pinnedTabIDs.contains($0.tabID) }
            let anyWebOrPinned = selTabs.contains {
                (pinnedTabIDs.contains($0.tabID)) || (($0.currentURL?.isWebURL ?? false) && !$0.isNativeInternalPage)
            }
            let anyAudio = selTabs.contains { $0.isPlayingAudio || $0.isAudioMuted }
            let allMuted = selTabs.filter { $0.isPlayingAudio || $0.isAudioMuted }.allSatisfy { $0.isAudioMuted }

            addItem("Reload \(n) Tabs", action: #selector(tabCtxReloadSelectedTabs), symbol: "arrow.clockwise")
            addItem(allPinned ? "Unpin \(n) Tabs" : "Pin \(n) Tabs", action: #selector(tabCtxTogglePinSelectedTabs), symbol: allPinned ? "pin.slash" : "pin", enabled: anyWebOrPinned)
            if anyAudio {
                addItem(allMuted ? "Unmute \(n) Tabs" : "Mute \(n) Tabs", action: #selector(tabCtxToggleMuteSelectedTabs), symbol: allMuted ? "speaker.wave.2" : "speaker.slash")
            }
            addItem("Duplicate \(n) Tabs", action: #selector(tabCtxDuplicateSelectedTabs))
            menu.addItem(.separator())
            addItem("Close \(n) Tabs", action: #selector(tabCtxCloseSelectedTabs))
            if tabs.count > n {
                addItem("Close Other Tabs", action: #selector(tabCtxCloseOtherUnselectedTabs))
                addItem("Move \(n) Tabs to New Window", action: #selector(tabCtxMoveSelectedTabsToNewWindow))
            }
            menu.addItem(.separator())
            addItem("Deselect Tabs", action: #selector(tabCtxClearSelection))
            return menu
        }

        // Active tab shows Copy Link & Paste and Search / Go at top (matching Safari)
        if isActiveTab {
            addItem("Copy Link", action: #selector(tabCtxCopyLink), symbol: "link", enabled: isWebURL)
            let clipText = NSPasteboard.general.string(forType: .string)?.trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
            let clipIsURL = clipText.hasPrefix("http://") || clipText.hasPrefix("https://")
            addItem(
                clipIsURL ? "Paste and Go" : "Paste and Search",
                action: #selector(tabCtxPasteAndSearch),
                symbol: "magnifyingglass",
                enabled: !clipText.isEmpty
            )
            menu.addItem(.separator())
        }

        addItem(isPinned ? "Unpin Tab" : "Pin Tab", action: #selector(tabCtxTogglePin), enabled: isWebURL || isPinned)
        addItem("Duplicate Tab", action: #selector(tabCtxDuplicateTab))

        if tabs.count > 1 {
            menu.addItem(.separator())
            addItem("Close Tab", action: #selector(tabCtxCloseTab))
            addItem("Close Other Tabs", action: #selector(tabCtxCloseOtherTabs))
            if index > 0 {
                addItem("Close Tabs to the Left", action: #selector(tabCtxCloseTabsToLeft))
            }
            if index < tabs.count - 1 {
                addItem("Close Tabs to the Right", action: #selector(tabCtxCloseTabsToRight))
            }
            addItem("Move Tab to New Window", action: #selector(tabCtxMoveToNewWindow))
        }

        menu.addItem(.separator())
        let arrangeItem = NSMenuItem(title: "Arrange Tabs By", action: nil, keyEquivalent: "")
        let arrangeSub = NSMenu(title: "Arrange Tabs By")
        let byTitle = NSMenuItem(title: "Title", action: #selector(tabCtxArrangeByTitle), keyEquivalent: "")
        byTitle.target = self
        let bySite = NSMenuItem(title: "Website", action: #selector(tabCtxArrangeByWebsite), keyEquivalent: "")
        bySite.target = self
        arrangeSub.addItem(byTitle)
        arrangeSub.addItem(bySite)
        arrangeItem.submenu = arrangeSub
        menu.addItem(arrangeItem)

        if isActiveTab, isWebURL, let host = tab.currentURL?.host, !host.isEmpty {
            menu.addItem(.separator())
            let displayHost = host.hasPrefix("www.") ? String(host.dropFirst(4)) : host
            addItem("Settings for \(displayHost)…", action: #selector(tabCtxWebsiteSettings))
        }

        return menu
    }

    private func contextTargetTabIndex() -> Int? {
        guard let tid = contextMenuTabID else { return nil }
        return tabs.firstIndex(where: { $0.tabID == tid })
    }

    @objc private func tabCtxCopyLink() {
        guard let idx = contextTargetTabIndex(), let url = tabs[idx].currentURL else { return }
        let pb = NSPasteboard.general
        pb.clearContents()
        pb.setString(url.absoluteString, forType: .string)
        pb.writeObjects([url as NSURL])
    }

    @objc private func tabCtxPasteAndSearch() {
        guard let clip = NSPasteboard.general.string(forType: .string)?.trimmingCharacters(in: .whitespacesAndNewlines),
              !clip.isEmpty else { return }
        if let idx = contextTargetTabIndex(), idx != activeTabIndex {
            selectTab(at: idx)
        }
        let targetURL = URLInputNormalizer.normalize(clip, isPrivate: isPrivate)
        if !SXBrowserTab.promptForExternalURL(targetURL, in: window) { performActiveTabNavigation(to: targetURL) }
    }

    @objc private func tabCtxTogglePin() {
        guard let idx = contextTargetTabIndex() else { return }
        let tab = tabs[idx]
        if pinnedTabIDs.contains(tab.tabID) {
            pinnedTabIDs.remove(tab.tabID)
            // Move unpinned tab right after all remaining pinned tabs
            let remainingPinned = tabs.filter { pinnedTabIDs.contains($0.tabID) }.count
            let destIdx = max(0, min(tabs.count - 1, remainingPinned))
            if destIdx != idx {
                let moved = tabs.remove(at: idx)
                tabs.insert(moved, at: destIdx)
                if activeTabIndex == idx {
                    activeTabIndex = destIdx
                } else if idx < activeTabIndex && destIdx >= activeTabIndex {
                    activeTabIndex -= 1
                } else if idx > activeTabIndex && destIdx <= activeTabIndex {
                    activeTabIndex += 1
                }
            }
        } else {
            pinnedTabIDs.insert(tab.tabID)
            let destIdx = tabs.prefix(idx).filter { pinnedTabIDs.contains($0.tabID) }.count
            if destIdx != idx {
                let moved = tabs.remove(at: idx)
                tabs.insert(moved, at: destIdx)
                if activeTabIndex == idx {
                    activeTabIndex = destIdx
                } else if idx > activeTabIndex && destIdx <= activeTabIndex {
                    activeTabIndex += 1
                }
            }
            // Match Safari (video_1.mov): if every tab is now pinned, open a Start Page tab on the right while keeping the pinned tab active
            let hasUnpinned = tabs.contains { !pinnedTabIDs.contains($0.tabID) }
            if !hasUnpinned {
                createNewTab(url: URL(string: "safarium://start")!, activate: false)
            }
        }
        refreshToolbarUI(animatedTabBar: true)
    }

    @objc private func tabCtxDuplicateTab() {
        guard let idx = contextTargetTabIndex() else { return }
        let target = tabs[idx].currentURL ?? URL(string: "safarium://start")!
        createNewTab(url: target, activate: true)
    }

    @objc private func tabCtxCloseTab() {
        guard let idx = contextTargetTabIndex() else { return }
        closeTab(at: idx)
    }

    @objc private func tabCtxCloseOtherTabs() {
        guard let keepID = contextMenuTabID else { return }
        for i in stride(from: tabs.count - 1, through: 0, by: -1) {
            if tabs[i].tabID != keepID && !pinnedTabIDs.contains(tabs[i].tabID) {
                closeTab(at: i)
            }
        }
    }

    @objc private func tabCtxCloseTabsToLeft() {
        guard let idx = contextTargetTabIndex(), idx > 0 else { return }
        for i in stride(from: idx - 1, through: 0, by: -1) {
            if !pinnedTabIDs.contains(tabs[i].tabID) { closeTab(at: i) }
        }
    }

    @objc private func tabCtxCloseTabsToRight() {
        guard let idx = contextTargetTabIndex(), idx < tabs.count - 1 else { return }
        for i in stride(from: tabs.count - 1, through: idx + 1, by: -1) {
            if !pinnedTabIDs.contains(tabs[i].tabID) { closeTab(at: i) }
        }
    }

    @objc private func tabCtxMoveToNewWindow() {
        guard tabs.count > 1,
              let idx = contextTargetTabIndex(),
              let win = window,
              let appDelegate = NSApp.delegate as? AppDelegate,
              let transfer = detachTabForTransfer(tabID: tabs[idx].tabID) else { return }
        let nextFrame = win.frame.offsetBy(dx: 28, dy: -28)
        appDelegate.openWindow(withTransferredTab: transfer, frame: nextFrame, isPrivate: isPrivate)
    }

    @objc private func tabCtxReloadSelectedTabs() {
        reloadActiveTab()
    }

    @objc private func tabCtxTogglePinSelectedTabs() {
        let indices = orderedSelectedTabIndices()
        guard !indices.isEmpty else { return }
        let selTabs = indices.map { tabs[$0] }
        let allPinned = selTabs.allSatisfy { pinnedTabIDs.contains($0.tabID) }
        if allPinned {
            for t in selTabs { pinnedTabIDs.remove(t.tabID) }
        } else {
            for t in selTabs where (t.currentURL?.isWebURL ?? false) && !t.isNativeInternalPage {
                pinnedTabIDs.insert(t.tabID)
            }
        }
        // Keep all pinned tabs grouped at the leading edge in their existing relative order.
        let activeID = activeTab?.tabID
        let pinned = tabs.filter { pinnedTabIDs.contains($0.tabID) }
        let regular = tabs.filter { !pinnedTabIDs.contains($0.tabID) }
        tabs = pinned + regular
        if let activeID, let newIdx = tabs.firstIndex(where: { $0.tabID == activeID }) {
            activeTabIndex = newIdx
        }
        refreshToolbarUI(animatedTabBar: true)
        if !isPrivate { onSessionStateDidChange?() }
    }

    @objc private func tabCtxToggleMuteSelectedTabs() {
        let indices = orderedSelectedTabIndices()
        let selTabs = indices.map { tabs[$0] }
        let audioTabs = selTabs.filter { $0.isPlayingAudio || $0.isAudioMuted }
        let shouldMute = !audioTabs.allSatisfy { $0.isAudioMuted }
        for t in selTabs {
            t.setAudioMuted(shouldMute)
        }
        refreshToolbarUI(animatedTabBar: false)
    }

    @objc private func tabCtxDuplicateSelectedTabs() {
        let indices = orderedSelectedTabIndices()
        guard !indices.isEmpty else { return }
        let urls = indices.map { tabs[$0].currentURL }
        clearMultiTabSelection()
        for url in urls {
            createNewTab(url: url, activate: false)
        }
    }

    @objc private func tabCtxCloseSelectedTabs() {
        closeSelectedTabs()
    }

    @objc private func tabCtxCloseOtherUnselectedTabs() {
        let keep = selectedTabIDs
        guard keep.count > 1 else { return }
        for i in stride(from: tabs.count - 1, through: 0, by: -1) {
            if !keep.contains(tabs[i].tabID) {
                closeTab(at: i)
            }
        }
        clearMultiTabSelection()
    }

    @objc private func tabCtxMoveSelectedTabsToNewWindow() {
        let indices = orderedSelectedTabIndices()
        guard indices.count > 1,
              tabs.count > indices.count,
              let win = window,
              let appDelegate = NSApp.delegate as? AppDelegate else { return }
        let idsToMove = indices.map { tabs[$0].tabID }
        clearMultiTabSelection()
        var transfers: [DetachedTabTransfer] = []
        for tid in idsToMove {
            if let tr = detachTabForTransfer(tabID: tid) {
                transfers.append(tr)
            }
        }
        guard let first = transfers.first else { return }
        let nextFrame = win.frame.offsetBy(dx: 28, dy: -28)
        guard let newWC = appDelegate.openWindow(withTransferredTab: first, frame: nextFrame, isPrivate: isPrivate) else { return }
        for (offset, tr) in transfers.dropFirst().enumerated() {
            newWC.acceptTransferredTab(tr, atIndex: offset + 1, activate: false, animatedTabBar: false)
        }
    }

    @objc private func tabCtxClearSelection() {
        clearMultiTabSelection()
    }

    @objc private func tabCtxArrangeByTitle() {
        guard tabs.count > 1 else { return }
        let activeID = activeTab?.tabID
        tabs.sort { a, b in
            let pa = pinnedTabIDs.contains(a.tabID)
            let pb = pinnedTabIDs.contains(b.tabID)
            if pa != pb { return pa }
            return a.title.localizedCaseInsensitiveCompare(b.title) == .orderedAscending
        }
        if let activeID, let newIdx = tabs.firstIndex(where: { $0.tabID == activeID }) {
            activeTabIndex = newIdx
        }
        refreshToolbarUI(animatedTabBar: true)
    }

    @objc private func tabCtxArrangeByWebsite() {
        guard tabs.count > 1 else { return }
        let activeID = activeTab?.tabID
        tabs.sort { a, b in
            let pa = pinnedTabIDs.contains(a.tabID)
            let pb = pinnedTabIDs.contains(b.tabID)
            if pa != pb { return pa }
            let ha = a.currentURL?.host ?? a.title
            let hb = b.currentURL?.host ?? b.title
            return ha.localizedCaseInsensitiveCompare(hb) == .orderedAscending
        }
        if let activeID, let newIdx = tabs.firstIndex(where: { $0.tabID == activeID }) {
            activeTabIndex = newIdx
        }
        refreshToolbarUI(animatedTabBar: true)
    }

    @objc private func tabCtxWebsiteSettings() {
        showWebsiteSettingsPopoverForActiveTab()
    }

    private func showWebsiteSettingsPopoverForActiveTab() {
        guard let tab = activeTab,
              let host = BrowserSettings.normalizedHost(from: tab.currentURL),
              !host.isEmpty else {
            (NSApp.delegate as? AppDelegate)?.showSettingsWindow(pane: .websites)
            return
        }
        websiteSettingsPopover.onPageZoomChanged = { [weak tab] factor in
            tab?.setPageZoomFactor(factor)
        }
        websiteSettingsPopover.onAdaptiveDarkModeChanged = { [weak tab] enabled in
            guard let tab else { return }
            let js = enabled
                ? "(function(){if(!document.getElementById('sx-adaptive-dark')){var s=document.createElement('style');s.id='sx-adaptive-dark';s.textContent='html{filter:invert(0.92) hue-rotate(180deg)!important;background:#111!important;}img,video,picture,canvas,svg{filter:invert(1) hue-rotate(180deg)!important;}';(document.head||document.documentElement).appendChild(s);}})();"
                : "(function(){var el=document.getElementById('sx-adaptive-dark');if(el)el.remove();})();"
            tab.executeJavaScript(js)
        }
        websiteSettingsPopover.onContentBlockersChanged = { [weak self, weak tab] enabled in
            guard let self else { return }
            let effective = BrowserSettings.shared.preventCrossSiteTracking && enabled
            if let tab {
                self.resetTabPrivacyStatsBeforeReload(for: tab, overrideProtectionsEnabled: effective)
            }
            self.engine.syncPrivacyPolicy(BrowserSettings.shared.privacyPolicyDictionary())
            self.refreshPrivacyShieldUI()
            if let tab {
                if tab === self.activeTab {
                    self.tabAddressBar.beginImmediateReloadFeedback(forTabID: tab.tabID)
                }
                tab.reload()
            }
        }
        websiteSettingsPopover.show(forHost: host, relativeTo: tabAddressBar.activePillAnchorView)
    }

    func arrangeTabsByTitle() {
        guard tabs.count > 1 else { return }
        let ordered = tabs.sorted {
            $0.title.localizedCaseInsensitiveCompare($1.title) == .orderedAscending
        }.map(\.tabID)
        reorderTabs(matchingOrder: ordered)
    }

    func arrangeTabsByWebsite() {
        guard tabs.count > 1 else { return }
        let ordered = tabs.sorted {
            let h0 = URLInputNormalizer.displayDomain(for: $0.currentURL)
            let h1 = URLInputNormalizer.displayDomain(for: $1.currentURL)
            if h0.caseInsensitiveCompare(h1) == .orderedSame {
                return $0.title.localizedCaseInsensitiveCompare($1.title) == .orderedAscending
            }
            return h0.localizedCaseInsensitiveCompare(h1) == .orderedAscending
        }.map(\.tabID)
        reorderTabs(matchingOrder: ordered)
    }

    func toggleMuteActiveTab() {
        guard let tab = activeTab, !tab.isStartPage else { return }
        tab.setAudioMuted(!tab.isAudioMuted)
    }

    func muteOtherTabs() {
        guard let currentID = activeTab?.tabID else { return }
        for tab in tabs where tab.tabID != currentID && !tab.isStartPage {
            tab.setAudioMuted(true)
        }
    }

    var isActiveTabMuted: Bool {
        activeTab?.isAudioMuted ?? false
    }

    var openTabCount: Int { tabs.count }

    var activeHostDisplayName: String? {
        guard let tab = activeTab, !tab.isStartPage else { return nil }
        return BrowserSettings.normalizedHost(from: tab.currentURL)
    }

    var isSidebarCurrentlyOpen: Bool { isSidebarOpen }

    var isTabOverviewCurrentlyOpen: Bool { tabOverviewView.isPresented }

    var hasRecentlyClosedTabs: Bool { !closedTabURLs.isEmpty }

    var recentClosedURLsForMenu: [URL] { Array(closedTabURLs.reversed().prefix(10)) }

    /// Closed tabs, most recent first, with the title each had (for the Recently Closed menu).
    var recentClosedTabsForMenu: [(url: URL, title: String)] {
        let n = min(closedTabURLs.count, closedTabMeta.count)
        return (0..<n).reversed().prefix(10).map { (closedTabURLs[$0], closedTabMeta[$0].title) }
    }

    /// The window's web tabs, in order, for the Recently Closed record of this window.
    var tabsForClosedWindowRecord: [(url: URL, title: String)] {
        tabs.compactMap { tab in
            guard let url = tab.currentURL, !tab.isStartPage, url.isWebURL else { return nil }
            return (url, tab.title)
        }
    }

    func reopenClosedTab(atReversedIndex idx: Int) {
        let actualIdx = closedTabURLs.count - 1 - idx
        guard actualIdx >= 0 && actualIdx < closedTabURLs.count else { return }
        let url = closedTabURLs.remove(at: actualIdx)
        let meta: (index: Int, wasPinned: Bool, title: String)? = (actualIdx < closedTabMeta.count)
            ? closedTabMeta.remove(at: actualIdx)
            : nil
        syncStartPageRecentlyClosedTabs()
        createNewTab(url: url, activate: true, atIndex: meta?.index, pinned: meta?.wasPinned ?? false)
    }

    func clearRecentlyClosedTabs() {
        closedTabURLs.removeAll()
        closedTabMeta.removeAll()
        syncStartPageRecentlyClosedTabs()
    }

    private func syncStartPageRecentlyClosedTabs() {
        guard !isPrivate else { return }
        let items = recentClosedTabsForMenu.prefix(6).map { item -> StartPageView.ClosedTabEntry in
            let clean = item.title.trimmingCharacters(in: .whitespacesAndNewlines)
            let fallback = URLInputNormalizer.displayDomain(for: item.url)
            return StartPageView.ClosedTabEntry(
                title: clean.isEmpty ? (fallback.isEmpty ? item.url.absoluteString : fallback) : clean,
                url: item.url
            )
        }
        startPageView.updateRecentlyClosedTabs(items)
    }

    func showBookmarksSidebar() {
        sidebarView.showBookmarksSection()
        if !isSidebarOpen {
            toggleSidebar()
        }
    }

    func showReadingListSidebar() {
        sidebarView.showReadingListSection()
        if !isSidebarOpen {
            toggleSidebar()
        }
    }

    func showTabsSidebar() {
        sidebarView.showTabsSection()
        if !isSidebarOpen {
            toggleSidebar()
        }
    }

    func toggleDownloadsPopover() {
        downloadController.togglePopover()
    }

    func handleEscapeOrStop() {
        if notifyMeModal != nil {
            closeNotifyMe()
            return
        }
        if isDistractionControlActive {
            finishDistractionControl(commit: false)
        } else if extensionsCoordinator.isDragSessionActive {
            extensionsCoordinator.cancelDrag()
        } else if customizeToolbarSheet.isPresented {
            customizeToolbarSheet.dismiss(animated: true)
        } else if !findBarView.isHidden {
            hideFindBar()
        } else if pageMenuPopover.isShown {
            pageMenuPopover.close()
        } else if tabOverviewView.isPresented {
            toggleTabOverview()
        } else if addressBarPopover.isShown {
            // Exact Safari 2-stage Esc: 1st Esc dismisses the popover while keeping the address bar focused.
            dismissAddressBarPopover()
        } else if tabAddressBar.isCurrentlyEditingAddress {
            tabAddressBar.endAddressEditing(restoreURL: true)
            window?.makeFirstResponder(nil)
        } else {
            activeTab?.stopLoading()
        }
    }

    func zoomInActiveTab() {
        guard let tab = activeTab, !tab.isStartPage else { return }
        let current = tab.pageZoomFactor
        let next = BrowserSettings.pageZoomValues.first(where: { $0 > current + 0.01 }) ?? BrowserSettings.pageZoomValues.last ?? 3.0
        tab.setPageZoomFactor(next)
        BrowserSettings.shared.setPageZoomFactor(next, for: tab.currentURL)
        syncPageTopInset(for: tab, zoomOverride: next)
    }

    func zoomOutActiveTab() {
        guard let tab = activeTab, !tab.isStartPage else { return }
        let current = tab.pageZoomFactor
        let prev = BrowserSettings.pageZoomValues.last(where: { $0 < current - 0.01 }) ?? BrowserSettings.pageZoomValues.first ?? 0.5
        tab.setPageZoomFactor(prev)
        BrowserSettings.shared.setPageZoomFactor(prev, for: tab.currentURL)
        syncPageTopInset(for: tab, zoomOverride: prev)
    }

    func resetZoomActiveTab() {
        guard let tab = activeTab, !tab.isStartPage else { return }
        tab.setPageZoomFactor(1.0)
        tab.resetPageScale()
        BrowserSettings.shared.setPageZoomFactor(1.0, for: tab.currentURL)
        syncPageTopInset(for: tab, zoomOverride: 1.0)
    }

    func openHistoryPage() {
        if let existingIdx = tabs.firstIndex(where: { $0.isHistoryPage }) {
            selectTab(at: existingIdx)
            historyPageView.reloadIfVisible()
            return
        }
        let historyURL = URL(string: "safarium://history")!
        if let active = activeTab, active.isStartPage {
            navigateActiveTab(to: historyURL)
        } else {
            createNewTab(url: historyURL, activate: true)
        }
    }

    private func updateToolbarForTabOverview(_ active: Bool) {
        guard isOverviewToolbarActive != active else { return }
        isOverviewToolbarActive = active
        tabAddressBar.isTabOverviewActive = active
        refreshToolbarUI()
    }

    func toggleTabOverview() {
        dismissAddressBarPopover()
        if tabOverviewView.isPresented || overviewOpenTarget {
            pendingOverviewOpenToken += 1
            overviewOpenTarget = false
            tabOverviewView.closeAnimated(selectingTabID: activeTab?.tabID)
            return
        }

        overviewOpenTarget = true
        pendingOverviewOpenToken += 1
        let openToken = pendingOverviewOpenToken

        // Launch the overview zoom-out animation immediately on frame 0; background tabs wake as live GPU mirrors
        // only after `endZoomTransition(keepPresented: true)` settles so heavy background tabs never drop pinch/zoom frames.
        if self.overviewOpenTarget, self.pendingOverviewOpenToken == openToken {
            self.setOverviewSnapshotCapturePaused(true)
            self.tabOverviewView.apply(theme: self.chromeController.currentTheme)
            self.tabOverviewView.openAnimated(cards: self.buildOverviewCardModels())
        }
    }

    private var overviewRefreshToken: Int = 0
    private var liveOverviewMirrorTabIDs: Set<String> = []
    private static let maxLiveOverviewMirrorTabs = 16

    func debugOverviewSelectTab(at index: Int) {
        guard tabOverviewView.isPresented, index >= 0, index < tabs.count else { return }
        let targetID = tabs[index].tabID
        tabOverviewView.closeAnimated(
            selectingTabID: targetID,
            beforeHide: { [weak self] in
                self?.tabOverviewView.onSelectTab?(targetID)
            }
        )
    }

    /// Wakes visible background web tabs invisibly behind the active tab in small staggered batches AFTER the
    /// overview zoom/pinch has settled so Chromium never spikes CPU/GPU mid-gesture.
    private func beginLiveOverviewMirrors() {
        guard tabOverviewView.isPresented, !tabOverviewView.isTransitioning, !pinchCoordinator.isActive else { return }
        let activeIdx = max(0, min(activeTabIndex, max(0, tabs.count - 1)))
        let activeID = activeTab?.tabID
        let backgroundCandidates = tabs.enumerated()
            .filter {
                let t = $0.element
                guard !t.isNativeInternalPage,
                      tabLoadErrors[t.tabID] == nil,
                      t.tabID != activeID else { return false }
                // Background tabs that already have a crisp zero-copy IOSurface or cached snapshot stay
                // frozen like Safari so heavy YouTube/Reddit background tabs never burn GPU/CPU or wake video.
                if t.currentFrameSurface != nil && t.currentFrameSize.width > 1 { return false }
                if t.cachedSnapshot != nil { return false }
                return true
            }
            .sorted { abs($0.offset - activeIdx) < abs($1.offset - activeIdx) }
            .prefix(Self.maxLiveOverviewMirrorTabs)
            .map(\.element)

        overviewRefreshToken += 1
        let token = overviewRefreshToken

        if backgroundCandidates.isEmpty {
            syncLiveOverviewMirrors(token: token, fallbackAfterSync: true)
            return
        }

        // Immediately kick parallel snapshot capture for any background tabs still missing a preview,
        // rather than waiting 240ms+ behind mirror batches.
        syncLiveOverviewMirrors(token: token, fallbackAfterSync: true)
    }

    private func syncLiveOverviewMirrors(token: Int, fallbackAfterSync: Bool) {
        guard overviewRefreshToken == token,
              tabOverviewView.isPresented,
              !tabOverviewView.isTransitioning,
              !pinchCoordinator.isActive,
              !tabOverviewView.isHidden else { return }

        let activeID = activeTab?.tabID
        var missingLiveTabs: [BrowserTabEngine] = []
        for tab in tabs where !tab.isNativeInternalPage && tabLoadErrors[tab.tabID] == nil {
            let isLiveCandidate = (tab.tabID == activeID) || liveOverviewMirrorTabIDs.contains(tab.tabID)
            if isLiveCandidate, let live = tab.makeLiveContentMirrorLayer() {
                tabOverviewView.updateLiveLayer(live, forTabID: tab.tabID)
            } else if fallbackAfterSync && !tabOverviewView.hasLiveLayer(forTabID: tab.tabID) {
                if let surface = tab.currentFrameSurface, tab.currentFrameSize.width > 1 {
                    tabOverviewView.updateFrameSurface(surface, size: tab.currentFrameSize, forTabID: tab.tabID)
                } else if tab.cachedSnapshot == nil {
                    missingLiveTabs.append(tab)
                }
            }
        }

        guard fallbackAfterSync, !missingLiveTabs.isEmpty,
              tabOverviewView.isPresented, !tabOverviewView.isTransitioning else { return }

        // Ensure detached background tabs are attached (hidden behind active tab) so captureSnapshot can paint them.
        for tab in missingLiveTabs where tab.contentView.superview !== webContentHost {
            tab.contentView.isHidden = true
            tab.attach(to: webContentHost)
            tab.contentView.frame = webContentHost.contentFrame
        }
        if let activeView = activeTab?.contentView, activeView.superview === webContentHost {
            webContentHost.sortSubviews({ v1, v2, ctx in
                let target = Unmanaged<NSView>.fromOpaque(ctx!).takeUnretainedValue()
                if v1 === target { return .orderedDescending }
                if v2 === target { return .orderedAscending }
                return .orderedSame
            }, context: Unmanaged.passUnretained(activeView).toOpaque())
        }

        // Capture up to 3 missing tab thumbnails concurrently instead of serially one-by-one.
        var nextIndex = 0
        let maxConcurrent = 3
        func launchNext() {
            guard nextIndex < missingLiveTabs.count,
                  self.overviewRefreshToken == token,
                  self.tabOverviewView.isPresented,
                  !self.tabOverviewView.isTransitioning else { return }
            let tab = missingLiveTabs[nextIndex]
            nextIndex += 1
            let tabID = tab.tabID
            tab.captureSnapshot(forceRefresh: true) { [weak self] image in
                guard let self else { return }
                if let image, self.overviewRefreshToken == token, self.tabOverviewView.isPresented {
                    self.tabOverviewView.updateSnapshot(image, forTabID: tabID)
                }
                launchNext()
            }
        }
        for _ in 0..<min(maxConcurrent, missingLiveTabs.count) {
            launchNext()
        }
    }

    private func endLiveOverviewMirrors(exceptTabID keptTabID: String? = nil) {
        let ids = liveOverviewMirrorTabIDs
        let activeID = activeTab?.tabID
        for tab in tabs where ids.contains(tab.tabID) && tab.tabID != activeID && tab.tabID != keptTabID {
            tab.setLiveOverviewMirrorActive(false)
            liveOverviewMirrorTabIDs.remove(tab.tabID)
        }
        if keptTabID == nil {
            liveOverviewMirrorTabIDs.removeAll()
        }
    }

    private func refreshOverviewNativePagesAndMirrors() {
        guard tabOverviewView.isPresented, !tabOverviewView.isTransitioning else { return }
        if tabs.contains(where: { $0.isStartPage }),
           let startSnap = captureStartPageSnapshot(allowCached: false) {
            for tab in tabs where tab.isStartPage {
                tabOverviewView.updateSnapshot(startSnap, forTabID: tab.tabID)
            }
        }
        if tabs.contains(where: { $0.isHistoryPage }),
           let histSnap = captureHistoryPageSnapshot() {
            for tab in tabs where tab.isHistoryPage {
                tabOverviewView.updateSnapshot(histSnap, forTabID: tab.tabID)
            }
        }
        for tab in tabs where !tab.isNativeInternalPage {
            if let err = tabLoadErrors[tab.tabID], let errSnap = captureErrorPageSnapshot(for: err) {
                tabOverviewView.updateSnapshot(errSnap, forTabID: tab.tabID)
            }
        }
        overviewRefreshToken += 1
        syncLiveOverviewMirrors(token: overviewRefreshToken, fallbackAfterSync: true)
    }

    private func setOverviewSnapshotCapturePaused(_ paused: Bool) {
        for tab in tabs {
            tab.setPreviewSnapshotPaused(paused)
        }
    }

    private func pruneOrphanedTabSnapshots() {
        // History snapshots are pruned automatically per-tab via NavigationSnapshotStore.prune(tabID:keepingEntryIDs:).
    }

    /// Opening the overview: re-take the active tab's exact frame and swap it into its card (~90 ms, during the zoom),
    /// in case the page changed since its last copy (animations, video, live content).
    private func refreshActiveOverviewCardFrame() {
        guard let tab = activeTab, !tab.isNativeInternalPage else { return }
        let tabID = tab.tabID
        tab.refreshCurrentFrame { [weak self] surface, size in
            guard let self, let surface, size.width > 1, !self.tabOverviewView.isHidden else { return }
            self.tabOverviewView.updateFrameSurface(surface, size: size, forTabID: tabID)
        }
    }

    private func buildOverviewCardModels() -> [TabOverviewView.CardModel] {
        let opening = !tabOverviewView.isPresented && tabOverviewView.isHidden
        var activeCardIsLive = false
        // Avoid synchronous Retina rasterization of hidden startPageView unless a Start Page tab actually exists
        let needsStartSnap = tabs.contains(where: { $0.isStartPage })
        let startSnap: NSImage? = needsStartSnap ? captureStartPageSnapshot(allowCached: true) : nil
        let needsHistorySnap = tabs.contains(where: { $0.isHistoryPage })
        let historySnap: NSImage? = needsHistorySnap ? captureHistoryPageSnapshot() : nil
        let models = tabs.enumerated().map { idx, tab in
            let loadErr = tab.isNativeInternalPage ? nil : tabLoadErrors[tab.tabID]
            let useLiveWeb = !tab.isNativeInternalPage && loadErr == nil
            let frameSurface = useLiveWeb ? tab.currentFrameSurface : nil
            let frameSize = useLiveWeb ? tab.currentFrameSize : .zero
            let hasZeroCopySurface = (frameSurface != nil && frameSize.width > 1)
            let snap: NSImage?
            if tab.isStartPage {
                snap = startSnap
            } else if tab.isHistoryPage {
                snap = historySnap
            } else if let loadErr {
                snap = captureErrorPageSnapshot(for: loadErr)
            } else if hasZeroCopySurface {
                // Zero-copy GPU IOSurface is already available; skip synchronous warm JPEG/PNG decode on pinch frame 0.
                snap = nil
            } else {
                snap = tab.cachedSnapshot ?? NavigationSnapshotStore.shared.snapshot(tabID: tab.tabID, entryID: tab.currentNavigationEntryID)?.image
            }
            return TabOverviewView.CardModel(
                id: tab.tabID,
                title: tab.title,
                url: tab.currentURL,
                favicon: tab.favicon,
                snapshot: snap,
                isActive: idx == activeTabIndex,
                frameSurface: frameSurface,
                frameSize: frameSize,
                liveLayer: {
                    let isLive = (idx == activeTabIndex) || liveOverviewMirrorTabIDs.contains(tab.tabID)
                    guard isLive, useLiveWeb, let live = tab.makeLiveContentMirrorLayer() else { return nil }
                    if idx == activeTabIndex { activeCardIsLive = true }
                    return live
                }()
            )
        }
        // A live card already shows the page as it is. Otherwise re-take its frame once the zoom has landed: the
        // capture is a full-resolution GPU readback + PNG encode that stalled the window server ~60-75 ms, i.e. the
        // zoom's (or pinch's) first frames.
        if opening && !activeCardIsLive {
            pendingActiveCardFrameRefresh = true
        }
        return models
    }

    private func captureHistoryPageSnapshot() -> NSImage? {
        let wasHidden = historyPageView.isHidden
        if wasHidden {
            historyPageView.isHidden = false
            historyPageView.layoutSubtreeIfNeeded()
        }
        defer { historyPageView.isHidden = wasHidden }
        return captureViewBitmap(historyPageView)
    }

    private func captureErrorPageSnapshot(for error: BrowserPageLoadError) -> NSImage? {
        let wasHidden = pageLoadErrorView.isHidden
        pageLoadErrorView.configure(error: error)
        if wasHidden {
            pageLoadErrorView.isHidden = false
            pageLoadErrorView.layoutSubtreeIfNeeded()
        }
        defer { pageLoadErrorView.isHidden = wasHidden }
        return captureViewBitmap(pageLoadErrorView)
    }

    private func captureStartPageSnapshot(allowCached: Bool = false) -> NSImage? {
        let size = startPageView.bounds.size
        if allowCached,
           let cached = cachedStartPageSnapshot,
           abs(cachedStartPageSnapshotSize.width - size.width) < 1.0,
           abs(cachedStartPageSnapshotSize.height - size.height) < 1.0 {
            return cached
        }
        let wasHidden = startPageView.isHidden
        if wasHidden {
            startPageView.isHidden = false
            startPageView.layoutSubtreeIfNeeded()
        }
        defer { startPageView.isHidden = wasHidden }
        guard startPageView.bounds.width > 10, startPageView.bounds.height > 10,
              let rep = startPageView.bitmapImageRepForCachingDisplay(in: startPageView.bounds) else {
            return nil
        }
        startPageView.cacheDisplay(in: startPageView.bounds, to: rep)
        let img = NSImage(size: startPageView.bounds.size)
        img.addRepresentation(rep)
        cachedStartPageSnapshot = img
        cachedStartPageSnapshotSize = startPageView.bounds.size
        return img
    }

    func toggleSidebar() {
        if tabOverviewView.isPresented || isOverviewToolbarActive { return }
        isSidebarOpen.toggle()
        if isSidebarOpen && sidebarView.isHidden {
            sidebarView.apply(theme: chromeController.currentTheme, animated: false)
        }
        tabAddressBar.isSidebarOpen = isSidebarOpen

        if MotionPreference.reduced || window?.isVisible != true {
            sidebarDisplayLink?.invalidate()
            sidebarDisplayLink = nil
            sidebarProgress = isSidebarOpen ? 1.0 : 0.0
            sidebarAnimTargetProgress = sidebarProgress
            sidebarAnimating = false
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            resetSidebarGPUTransforms()
            mainPaneLeadingConstraint?.constant = isSidebarOpen ? SafariMetrics.sidebarDefaultWidth : 0.0
            toolbarChainSidebarOpen = isSidebarOpen
            applyToolbarChainConstants(animated: false)
            sidebarView.isHidden = !isSidebarOpen
            sidebarView.setHeaderControlsHiddenForSlide(false)
            sidebarCluster.isHidden = isSidebarOpen
            if isSidebarOpen { sidebarView.flushPendingRebuildIfNeeded() }
            rootView.layoutSubtreeIfNeeded()
            CATransaction.commit()
            updateVerticalTabRailVisibility(animated: false)
            syncAndRedrawTabsAfterLayoutChange()
            return
        }

        let sidebarW = SafariMetrics.sidebarDefaultWidth
        let fullWinW = max(SafariMetrics.minWindowWidth, rootView.bounds.width)
        if !sidebarAnimating {
            sidebarAnimating = true
            tabAddressBar.beginExternalAnimation()
            // Keep mainPaneView at full window width (`leading = 0`) across the entire 120Hz slide
            // so ZERO Chromium IPC resizes happen on any animation frame!
            // When closing from settled open state, expand mainPaneView ONCE at frame 0 while applying
            // the matching `p = 1.0` GPU transforms in the exact same transaction (zero visual jump).
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            if (mainPaneLeadingConstraint?.constant ?? 0) > 0.5 {
                let preOpenBarFrame = tabAddressBar.frame
                mainPaneLeadingConstraint?.constant = 0.0
                toolbarChainSidebarOpen = false
                applyToolbarChainConstants(animated: false)
                rootView.layoutSubtreeIfNeeded()
                if let active = activeTab, !active.isNativeInternalPage {
                    let targetFrame = webContentHost.contentFrame
                    if active.contentView.frame != targetFrame {
                        active.contentView.frame = targetFrame
                    }
                }
                // Keep trackHostView at its exact open-sidebar screen rect at frame 0 before sliding back closed!
                let openBarInClosedCoords = NSRect(
                    x: preOpenBarFrame.minX + sidebarW,
                    y: preOpenBarFrame.minY,
                    width: preOpenBarFrame.width,
                    height: preOpenBarFrame.height
                )
                tabAddressBar.animateForSidebarTransition(
                    targetBarFrameInToolbar: openBarInClosedCoords,
                    targetToolbarWidth: max(320.0, fullWinW - sidebarW),
                    duration: 0.0,
                    timingFunction: SafariMetrics.tabReflowTimingFunction()
                )
            }
            sidebarView.isHidden = false
            sidebarCluster.isHidden = false
            sidebarCluster.alphaValue = 1.0
            applySidebarGPUTransforms(progress: sidebarProgress)
            CATransaction.commit()
        }

        if isSidebarOpen {
            sidebarView.isHidden = false
            sidebarView.flushPendingRebuildIfNeeded()
        }

        // Compute exact target bar rect in window coordinates so `tabAddressBar`'s track & slots glide
        // smoothly to their exact final open/closed width & center with ZERO overlap and ZERO end snap!
        let closedBarFrame = tabAddressBar.frame
        let leftGroupDelta = (sidebarW + 8.0) - closedLeftChainLeading
        let targetBarFrameInWindow: NSRect
        let targetPaneWidth: CGFloat
        if isSidebarOpen {
            let newLeadingX = closedBarFrame.minX + leftGroupDelta
            let newTrailingX = closedBarFrame.maxX
            targetBarFrameInWindow = NSRect(
                x: newLeadingX,
                y: closedBarFrame.minY,
                width: max(80.0, newTrailingX - newLeadingX),
                height: closedBarFrame.height
            )
            targetPaneWidth = max(320.0, fullWinW - sidebarW)
        } else {
            targetBarFrameInWindow = closedBarFrame
            targetPaneWidth = fullWinW
        }
        tabAddressBar.animateForSidebarTransition(
            targetBarFrameInToolbar: targetBarFrameInWindow,
            targetToolbarWidth: targetPaneWidth,
            duration: SafariMetrics.sidebarSlideDuration,
            timingFunction: CAMediaTimingFunction(controlPoints: 0.16, 1.0, 0.30, 1.0)
        )

        sidebarAnimStartProgress = sidebarProgress
        sidebarAnimTargetProgress = isSidebarOpen ? 1.0 : 0.0
        sidebarAnimStartTime = 0.0

        if sidebarDisplayLink == nil {
            let link = rootView.displayLink(target: self, selector: #selector(handleSidebarDisplayLink(_:)))
            link.preferFullRefreshRate()
            link.add(to: .main, forMode: .common)
            link.add(to: .main, forMode: .eventTracking)
            sidebarDisplayLink = link
        }
    }

    private func applySidebarGPUTransforms(progress p: CGFloat) {
        let sidebarW = SafariMetrics.sidebarDefaultWidth
        let leftGroupDelta = (sidebarW + 8.0) - closedLeftChainLeading
        // Exact Safari 27.3 sidebar capsule glide (`29_vert_sb_open.png`):
        // `[sidebar | v]` (above sidebarView) glides smoothly `x = 95 -> 157.5` while crossfading seamlessly into
        // `[+ | sidebar]` (`headerGlassCluster`, unclipped on sidebarView) across `p = 0.45..0.90`.
        let closedX = SafariMetrics.leftGroup1StartX
        let openX = sidebarW - 4.5 - SafariMetrics.sidebarHeaderCapsuleWidth
        let screenX = closedX + (openX - closedX) * p
        let cross = max(0.0, min(1.0, (p - 0.45) / 0.45))

        sidebarView.layer?.transform = CATransform3DMakeTranslation(-sidebarW * (1.0 - p), 0.0, 0.0)
        contentStageView.layer?.transform = CATransform3DMakeTranslation(sidebarW * p, 0.0, 0.0)
        verticalTabRailView.layer?.transform = CATransform3DMakeTranslation(sidebarW * p, 0.0, 0.0)
        separateTabStripView.layer?.transform = CATransform3DMakeTranslation(sidebarW * p, 0.0, 0.0)
        favoritesBarView.layer?.transform = CATransform3DMakeTranslation(sidebarW * p, 0.0, 0.0)
        findBarView.layer?.transform = CATransform3DMakeTranslation(sidebarW * p, 0.0, 0.0)

        // Continuously adjust lightweight native AppKit views' trailing bounds (`-sidebarW * p`) so Start Page
        // Favorites, Separate Tab Strip, Favorites Bar, and Find Bar stay right-aligned with ZERO end-of-slide snap
        // and ZERO Chromium WebView IPC resizes.
        let shrinkW = sidebarW * p
        let trailingDelta = -shrinkW
        var needsMainPaneLayout = false
        if !startPageView.isHidden {
            startPageView.applySidebarSlideTransform(paneShrinkWidth: shrinkW)
        }
        if !separateTabStripView.isHidden {
            separateTabStripTrailingConstraint?.constant = trailingDelta
            needsMainPaneLayout = true
        }
        if !favoritesBarView.isHidden {
            favoritesBarTrailingConstraint?.constant = trailingDelta
            needsMainPaneLayout = true
        }
        if !findBarView.isHidden {
            findBarTrailingConstraint?.constant = trailingDelta
            needsMainPaneLayout = true
        }
        if needsMainPaneLayout {
            mainPaneView.layoutSubtreeIfNeeded()
        }

        if sidebarCluster.isHidden {
            sidebarCluster.isHidden = false
            sidebarCluster.alphaValue = 1.0
        }
        if let clusterLayer = sidebarCluster.layer {
            clusterLayer.transform = CATransform3DMakeTranslation(screenX - closedX, 0.0, 0.0)
            let closedAlpha = Float(1.0 - cross)
            if abs(clusterLayer.opacity - closedAlpha) > 0.002 {
                clusterLayer.opacity = closedAlpha
            }
        }

        let headerLocalDelta = (closedX - openX + sidebarW) * (1.0 - p)
        sidebarView.applyHeaderSlideTransform(deltaX: headerLocalDelta, alpha: cross)

        for v in chainLeftSlidingViews {
            v.layer?.transform = CATransform3DMakeTranslation(leftGroupDelta * p, 0.0, 0.0)
        }
    }

    private func resetSidebarGPUTransforms() {
        sidebarView.layer?.transform = CATransform3DIdentity
        contentStageView.layer?.transform = CATransform3DIdentity
        verticalTabRailView.layer?.transform = CATransform3DIdentity
        separateTabStripView.layer?.transform = CATransform3DIdentity
        favoritesBarView.layer?.transform = CATransform3DIdentity
        findBarView.layer?.transform = CATransform3DIdentity
        startPageView.resetSidebarSlideTransform()
        startPageTrailingConstraint?.constant = 0.0
        separateTabStripTrailingConstraint?.constant = 0.0
        favoritesBarTrailingConstraint?.constant = 0.0
        findBarTrailingConstraint?.constant = 0.0
        sidebarCluster.layer?.transform = CATransform3DIdentity
        sidebarCluster.alphaValue = 1.0
        sidebarCluster.layer?.opacity = 1.0
        sidebarCluster.layer?.zPosition = 0
        sidebarView.setHeaderControlsHiddenForSlide(false)
        for v in [extensionsCoordinator.capsule(for: .afterSidebar), backForwardCluster, privacyShieldCluster,
                  leftCustomActionCluster, extensionsCoordinator.capsule(for: .leftOfAddressBar)] as [NSView] {
            v.layer?.transform = CATransform3DIdentity
        }
        tabAddressBar.layer?.transform = CATransform3DIdentity
    }

    @objc private func handleSidebarDisplayLink(_ link: CADisplayLink) {
        let duration: CFTimeInterval = SafariMetrics.sidebarSlideDuration
        let frameT = link.targetTimestamp > link.timestamp ? link.targetTimestamp : link.timestamp
        if sidebarAnimStartTime <= 0.0 {
            let nominalStep = link.targetTimestamp > link.timestamp ? min(1.0 / 60.0, link.targetTimestamp - link.timestamp) : (1.0 / 120.0)
            sidebarAnimStartTime = frameT - nominalStep
        }
        let elapsed = max(0.0, frameT - sidebarAnimStartTime)
        let rawT = min(1.0, elapsed / duration)

        // Exact macOS 27.3 Safari critically damped spring (`16_sidebar_open_1tab`: 0.35s, ω=20.5, ζ=1.0).
        let eased = SafariMetrics.criticallyDampedProgress(
            elapsed: elapsed,
            duration: duration,
            omega: SafariMetrics.sidebarSpringOmega
        )
        let progress = sidebarAnimStartProgress + (sidebarAnimTargetProgress - sidebarAnimStartProgress) * eased
        sidebarProgress = progress

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        applySidebarGPUTransforms(progress: progress)
        CATransaction.commit()

        if rawT >= 1.0 {
            finishSidebarAnimation()
        }
    }

    private func finishSidebarAnimation() {
        sidebarDisplayLink?.invalidate()
        sidebarDisplayLink = nil
        sidebarProgress = sidebarAnimTargetProgress

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        resetSidebarGPUTransforms()
        sidebarView.setHeaderControlsHiddenForSlide(false)
        if isSidebarOpen {
            mainPaneLeadingConstraint?.constant = SafariMetrics.sidebarDefaultWidth
            toolbarChainSidebarOpen = true
            applyToolbarChainConstants(animated: false)
            sidebarCluster.isHidden = true
            rootView.layoutSubtreeIfNeeded()
        } else {
            mainPaneLeadingConstraint?.constant = 0.0
            toolbarChainSidebarOpen = false
            applyToolbarChainConstants(animated: false)
            sidebarView.isHidden = true
            sidebarCluster.isHidden = false
            rootView.layoutSubtreeIfNeeded()
        }
        CATransaction.commit()

        if sidebarAnimating {
            sidebarAnimating = false
            tabAddressBar.endExternalAnimation()
        }
        updateVerticalTabRailVisibility(animated: false)
        syncAndRedrawTabsAfterLayoutChange()
    }

    // MARK: - Popovers & Auxiliary Actions

    private func showShareMenu() {
        guard canShareActiveTab,
              let url = activeTab?.currentURL,
              let anchor = rightActionCapsule.button(for: "share") ?? leftCustomActionCapsule.button(for: "share") else { return }
        let picker = NSSharingServicePicker(items: [url])
        picker.show(relativeTo: anchor.bounds, of: anchor, preferredEdge: .minY)
    }

    private func showDownloadsPopover() {
        downloadController.togglePopover()
    }

    private func effectiveProtectionsEnabled(forHost cleanHost: String) -> Bool {
        guard BrowserSettings.shared.preventCrossSiteTracking else { return false }
        return cleanHost.isEmpty ? true : BrowserSettings.shared.isContentBlockersEnabled(forHost: cleanHost)
    }

    private func resolvedSecurityState(for tab: BrowserTabEngine, url: URL?, cleanHost: String) -> ConnectionSecurityState {
        if tab.connectionSecurityState != .internalPage,
           let rawSecHost = tab.connectionSecurityHost, !rawSecHost.isEmpty,
           PrivacyDomainClassifier.sanitizeHostForStorage(rawSecHost) == cleanHost {
            return tab.connectionSecurityState
        }
        if let url, url.isWebURL {
            return url.scheme?.lowercased() == "https" ? .secureHTTPS : .insecureHTTP
        }
        return .internalPage
    }

    private func resetTabPrivacyStatsBeforeReload(for tab: BrowserTabEngine, overrideProtectionsEnabled: Bool? = nil) {
        let rawHost = tab.currentURL?.isWebURL == true ? (tab.currentURL?.host ?? "") : ""
        let cleanHost = rawHost.isEmpty ? "" : PrivacyDomainClassifier.sanitizeHostForStorage(rawHost)
        let prot = overrideProtectionsEnabled ?? effectiveProtectionsEnabled(forHost: cleanHost)
        let sec = resolvedSecurityState(for: tab, url: tab.currentURL, cleanHost: cleanHost)
        PrivacyReportStore.shared.resetTabStats(
            forTabID: tab.tabID,
            host: cleanHost,
            isPrivate: isPrivate,
            securityState: sec,
            protectionsEnabled: prot,
            preserveMatchingHostEvents: false
        )
    }

    func showPrivacyPopover() {
        if privacyPopover.isShown {
            privacyPopover.close()
            privacySummaryWorkItem?.cancel()
            privacySummaryWorkItem = nil
            return
        }
        dismissAddressBarPopover()
        pageMenuPopover.close()
        websiteSettingsPopover.close()

        let snapshot = currentActiveTabPrivacySnapshot()
        let summary: PrivacyReportSummary
        if isPrivate {
            summary = .empty
        } else {
            summary = PrivacyReportStore.shared.summary(days: 30)
            cachedPrivacySummary = summary
            lastPrivacySummaryRefreshTime = CACurrentMediaTime()
        }
        let anchor = privacyPopoverAnchorView()
        privacyPopover.show(snapshot: snapshot, summary: summary, relativeTo: anchor)
    }

    private func privacyPopoverAnchorView() -> NSView {
        if toolbarCustomizationStore.side(for: .privacyReport) != nil {
            if !leftCustomActionCluster.isHidden,
               let leftBtn = leftCustomActionCapsule.button(for: "privacyReport"),
               !leftBtn.isHidden {
                return leftBtn
            }
            if !rightGlassContainer.isHidden,
               let rightBtn = rightActionCapsule.button(for: "privacyReport"),
               !rightBtn.isHidden {
                return rightBtn
            }
        }
        if !privacyShieldCluster.isHidden,
           let btn = privacyShieldCapsule.button(for: "privacyShield"),
           !btn.isHidden {
            return btn
        }
        return tabAddressBar.activePillAnchorView
    }

    private func currentActiveTabPrivacySnapshot() -> TabPrivacySnapshot {
        guard let tab = activeTab else {
            return .empty(tabID: "", isPrivate: isPrivate, protectionsEnabled: BrowserSettings.shared.preventCrossSiteTracking)
        }
        if let existing = PrivacyReportStore.shared.tabSnapshot(forTabID: tab.tabID) {
            return existing
        }
        let rawHost = tab.currentURL?.isWebURL == true ? (tab.currentURL?.host ?? "") : ""
        let cleanHost = rawHost.isEmpty ? "" : PrivacyDomainClassifier.sanitizeHostForStorage(rawHost)
        let prot = effectiveProtectionsEnabled(forHost: cleanHost)
        let sec = resolvedSecurityState(for: tab, url: tab.currentURL, cleanHost: cleanHost)
        return .empty(
            tabID: tab.tabID,
            host: cleanHost,
            isPrivate: isPrivate,
            securityState: sec,
            protectionsEnabled: prot
        )
    }

    private func scheduleDebouncedPopoverSummaryRefresh() {
        guard !isPrivate, privacyPopover.isShown else { return }
        let now = CACurrentMediaTime()
        let elapsed = now - lastPrivacySummaryRefreshTime
        if elapsed >= 0.35 {
            privacySummaryWorkItem?.cancel()
            privacySummaryWorkItem = nil
            lastPrivacySummaryRefreshTime = now
            let fresh = PrivacyReportStore.shared.summary(days: 30)
            cachedPrivacySummary = fresh
            privacyPopover.update(snapshot: currentActiveTabPrivacySnapshot(), summary: fresh)
            return
        }
        guard privacySummaryWorkItem == nil else { return }
        let item = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.privacySummaryWorkItem = nil
            guard !self.isPrivate, self.privacyPopover.isShown else { return }
            self.lastPrivacySummaryRefreshTime = CACurrentMediaTime()
            let fresh = PrivacyReportStore.shared.summary(days: 30)
            self.cachedPrivacySummary = fresh
            self.privacyPopover.update(snapshot: self.currentActiveTabPrivacySnapshot(), summary: fresh)
        }
        privacySummaryWorkItem = item
        DispatchQueue.main.asyncAfter(deadline: .now() + (0.35 - elapsed), execute: item)
    }

    private func refreshPrivacyShieldUI() {
        let snapshot = currentActiveTabPrivacySnapshot()
        let effectiveTheme = chromeController.currentTheme
        let tint: NSColor
        switch snapshot.securityState {
        case .certificateError:
            tint = .systemRed
        case .insecureHTTP:
            tint = .systemOrange
        case .secureHTTPS, .upgradedHTTPS:
            tint = snapshot.protectionsEnabled
                ? NSColor(srgbRed: 0.20, green: 0.78, blue: 0.35, alpha: 1.0)
                : effectiveTheme.disabledInkColor
        case .internalPage:
            tint = snapshot.protectionsEnabled
                ? effectiveTheme.primaryInkColor
                : effectiveTheme.disabledInkColor
        }

        let tooltip: String
        if !snapshot.protectionsEnabled {
            tooltip = snapshot.host.isEmpty
                ? "Privacy Report — Protections turned off"
                : "Privacy Report — Protections paused for \(snapshot.host)"
        } else if snapshot.totalTrackersBlocked > 0 {
            let noun = snapshot.totalTrackersBlocked == 1 ? "tracker" : "trackers"
            tooltip = "Privacy Report — \(snapshot.totalTrackersBlocked) \(noun) prevented"
        } else if snapshot.securityState == .insecureHTTP {
            tooltip = "Privacy Report — Not Secure (HTTP)"
        } else if snapshot.securityState == .certificateError {
            tooltip = "Privacy Report — Certificate Warning"
        } else {
            tooltip = "Privacy Report"
        }

        privacyShieldCapsule.setTintColorOverride(tint, for: "privacyShield")
        leftCustomActionCapsule.setTintColorOverride(tint, for: "privacyReport")
        rightActionCapsule.setTintColorOverride(tint, for: "privacyReport")

        privacyShieldCapsule.setTooltip(tooltip, for: "privacyShield")
        leftCustomActionCapsule.setTooltip(tooltip, for: "privacyReport")
        rightActionCapsule.setTooltip(tooltip, for: "privacyReport")

        if privacyPopover.isShown {
            privacyPopover.update(snapshot: snapshot, summary: isPrivate ? .empty : cachedPrivacySummary)
            scheduleDebouncedPopoverSummaryRefresh()
        }
    }

    private func activeTabDomain() -> String {
        guard let tab = activeTab, !tab.isStartPage else { return "" }
        return URLInputNormalizer.displayDomain(for: tab.currentURL)
    }

    private func buildPopoverRecentGroups() -> [AddressBarPopoverController.RecentGroup] {
        let history = AssetLoader.shared.browsingHistory()
        let historyKey = (
            count: history.count,
            firstURL: history.first?.url ?? "",
            firstDate: history.first?.lastVisited.timeIntervalSince1970 ?? 0,
            lastURL: history.last?.url ?? ""
        )
        if cachedPopoverHistoryDomainKey == nil || cachedPopoverHistoryDomainKey! != historyKey {
            var historyByDomain: [String: (visitCount: Int, lastVisited: Date, title: String, url: URL)] = [:]
            var orderedDomains: [(domain: String, key: String, url: URL, title: String, visitedAt: Date, visitCount: Int)] = []
            orderedDomains.reserveCapacity(16)
            for hist in history {
                guard let url = URL(string: hist.url) else { continue }
                let domain = URLInputNormalizer.displayDomain(for: url)
                let domKey = domain.lowercased()
                let visits = max(1, hist.visitCount)
                if let existing = historyByDomain[domKey] {
                    historyByDomain[domKey] = (
                        visitCount: existing.visitCount + visits,
                        lastVisited: max(existing.lastVisited, hist.lastVisited),
                        title: existing.title,
                        url: existing.url
                    )
                } else {
                    historyByDomain[domKey] = (visits, hist.lastVisited, hist.title, url)
                    if orderedDomains.count < 16 {
                        orderedDomains.append((domain, domKey, url, hist.title, hist.lastVisited, visits))
                    }
                }
            }
            cachedPopoverHistoryDomainKey = historyKey
            cachedPopoverHistoryByDomain = historyByDomain
            cachedPopoverRecentHistoryOrder = orderedDomains
        }

        let historyByDomain = cachedPopoverHistoryByDomain
        var openTabCountByDomain: [String: Int] = [:]
        for tab in tabs where !tab.isStartPage {
            let key = URLInputNormalizer.displayDomain(for: tab.currentURL).lowercased()
            if !key.isEmpty {
                openTabCountByDomain[key, default: 0] += 1
            }
        }

        var groups: [AddressBarPopoverController.RecentGroup] = []
        var seenDomains = Set<String>()
        for entry in recentSites {
            let key = entry.domain.lowercased()
            seenDomains.insert(key)
            let openCount = openTabCountByDomain[key] ?? 0
            let histInfo = historyByDomain[key]
            groups.append(.init(
                domain: entry.domain,
                latestURL: entry.url,
                title: entry.title,
                count: max(1, max(openCount, histInfo?.visitCount ?? 0)),
                visitedAt: histInfo?.lastVisited ?? Date(),
                favicon: entry.favicon ?? FaviconCache.shared.memoryCachedIcon(forURLString: entry.url.absoluteString)
            ))
        }
        for item in cachedPopoverRecentHistoryOrder {
            if groups.count >= 8 { break }
            guard !seenDomains.contains(item.key) else { continue }
            seenDomains.insert(item.key)
            let aggVisits = historyByDomain[item.key]?.visitCount ?? item.visitCount
            groups.append(.init(
                domain: item.domain,
                latestURL: item.url,
                title: item.title,
                count: max(1, aggVisits),
                visitedAt: item.visitedAt,
                favicon: FaviconCache.shared.memoryCachedIcon(forURLString: item.url.absoluteString)
            ))
        }
        return groups
    }

    private func buildPopoverOpenTabs() -> [AddressBarPopoverController.OpenTabInfo] {
        tabs.enumerated().compactMap { idx, tab in
            guard let url = tab.currentURL else { return nil }
            return .init(
                id: tab.tabID,
                title: tab.title,
                url: url,
                favicon: tab.favicon,
                isActive: idx == activeTabIndex,
                isStartPage: tab.isStartPage
            )
        }
    }

    private func showAddressBarPopover(initialQuery: String = "") {
        guard let window else { return }
        if initialQuery.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty &&
            !BrowserSettings.shared.showFavoritesInSearch {
            dismissAddressBarPopover()
            return
        }
        addressBarPopover.show(
            below: tabAddressBar.activePillAnchorView,
            in: window,
            query: initialQuery,
            isDark: chromeController.currentTheme.prefersLightInk,
            isPrivate: isPrivate,
            recentGroups: buildPopoverRecentGroups(),
            openTabs: buildPopoverOpenTabs(),
            activeDomain: activeTabDomain()
        )
    }

    func dismissAddressBarPopover(animated: Bool = true) {
        addressBarPopover.close(animated: animated)
    }

    private func showPageMenu(relativeTo anchor: NSButton) {
        let tab = activeTab
        let domain = activeTabDomain()
        let host = DistractionControlStore.normalizedHost(for: tab?.currentURL)
        let isPageReady: Bool = {
            guard let tab else { return false }
            guard !tab.isStartPage, !tab.isNativeInternalPage, tabLoadErrors[tab.tabID] == nil else { return false }
            guard !tab.isLoading, tab.estimatedProgress >= 0.99 else { return false }
            if engine.isRealChromium {
                return visuallyReadyTabIDs.contains(tab.tabID)
            }
            return true
        }()
        let isDistractionAvailable = isPageReady && !host.isEmpty
        let hiddenCount = isDistractionAvailable ? DistractionControlStore.shared.hiddenCount(forHost: host) : 0
        let zoom = tab?.pageZoomFactor ?? 1.0
        let isDarkAppearance = chromeController.currentTheme.prefersLightInk

        pageMenuPopover.onDescribeExtension = { [weak self] in
            self?.showDescribeExtension()
        }
        pageMenuPopover.onNotifyMe = { [weak self] in
            self?.showNotifyMe()
        }
        pageMenuPopover.onHideDistractingItems = { [weak self] in
            self?.startDistractionControl()
        }
        pageMenuPopover.onShowHiddenItems = { [weak self] in
            self?.showHiddenDistractingItems()
        }
        pageMenuPopover.onSelectZoom = { [weak self] factor in
            self?.activeTab?.setPageZoomFactor(factor)
        }
        pageMenuPopover.onFindOnPage = { [weak self] in
            self?.showFindBar()
        }
        pageMenuPopover.onReloadPage = { [weak self] in
            self?.reloadActiveTab()
        }
        pageMenuPopover.onWebsiteSettings = { [weak self] in
            self?.showWebsiteSettingsPopoverForActiveTab()
        }

        pageMenuPopover.toggle(
            relativeTo: anchor,
            state: .init(
                domain: domain,
                zoomFactor: zoom,
                isDarkAppearance: isDarkAppearance,
                hiddenItemCount: hiddenCount,
                isDistractionControlAvailable: isDistractionAvailable,
                canDescribeExtension: !isPrivate && engine.isRealChromium,
                canNotifyMe: !isPrivate && engine.isRealChromium && NotifyMeTask.pageURL(tab?.currentURL) != nil,
                hasNotifyMeTask: displayedNotifyMeTask != nil && notifyMeBannerURL == tab?.currentURL
            )
        )
    }

    // MARK: - Distraction Control ("Hide Distracting Items")

    func startDistractionControl() {
        guard let tab = activeTab, !tab.isStartPage, !tab.isNativeInternalPage else { return }
        let host = DistractionControlStore.normalizedHost(for: tab.currentURL)
        guard !host.isEmpty else { return }

        dismissAddressBarPopover()
        extensionPopoverController.close()
        pageMenuPopover.close()

        isDistractionControlActive = true
        distractionSessionTabID = tab.tabID
        distractionSessionHost = host
        distractionSessionSelectors = []

        let existing = DistractionControlStore.shared.selectors(forHost: host)
        tab.executeJavaScript(DistractionControlStore.enterPickerScript(existingSelectors: existing))
        tabAddressBar.setDistractionControlMode(active: true, sessionHiddenCount: 0)
        if let win: NSWindow = self.window {
            win.makeFirstResponder(tab.contentView)
        }
    }

    func finishDistractionControl(commit: Bool) {
        guard isDistractionControlActive else { return }
        let tabID = distractionSessionTabID
        let host = distractionSessionHost
        let pendingSelectors = distractionSessionSelectors

        isDistractionControlActive = false
        distractionSessionTabID = nil
        distractionSessionHost = ""
        distractionSessionSelectors = []

        if commit && !pendingSelectors.isEmpty && !host.isEmpty {
            DistractionControlStore.shared.addSelectors(pendingSelectors, forHost: host)
        }
        if let tab = tabs.first(where: { $0.tabID == tabID }) ?? activeTab {
            tab.executeJavaScript(DistractionControlStore.exitPickerScript(commit: commit))
        }
        tabAddressBar.setDistractionControlMode(active: false, sessionHiddenCount: 0)
        syncDistractionControlBadge()
    }

    func showHiddenDistractingItems() {
        guard let tab = activeTab, !tab.isStartPage, !tab.isNativeInternalPage else { return }
        let host = DistractionControlStore.normalizedHost(for: tab.currentURL)
        guard !host.isEmpty else { return }
        let selectors = DistractionControlStore.shared.selectors(forHost: host)
        DistractionControlStore.shared.clearSelectors(forHost: host)
        tab.executeJavaScript(DistractionControlStore.showHiddenItemsScript(selectors: selectors))
        syncDistractionControlBadge()
    }

    private func applySavedDistractionRules(for tab: BrowserTabEngine) {
        guard !tab.isStartPage, !tab.isNativeInternalPage else { return }
        let host = DistractionControlStore.normalizedHost(for: tab.currentURL)
        guard !host.isEmpty else { return }
        let selectors = DistractionControlStore.shared.selectors(forHost: host)
        guard !selectors.isEmpty else { return }
        tab.executeJavaScript(DistractionControlStore.applyRulesScript(selectors: selectors))
    }

    private func syncDistractionControlBadge() {
        guard let tab = activeTab, !tab.isStartPage, !tab.isNativeInternalPage else {
            tabAddressBar.setHiddenDistractingItemsCount(0)
            return
        }
        let host = DistractionControlStore.normalizedHost(for: tab.currentURL)
        let count = host.isEmpty ? 0 : DistractionControlStore.shared.hiddenCount(forHost: host)
        tabAddressBar.setHiddenDistractingItemsCount(count)
    }

    @objc private func menuCustomizeToolbarAction() { toggleCustomizeToolbarSheet() }

    // MARK: - Customize Toolbar Sheet

    func toggleCustomizeToolbarSheet() {
        if customizeToolbarSheet.isPresented {
            customizeToolbarSheet.dismiss(animated: true)
            return
        }
        dismissAddressBarPopover()
        extensionPopoverController.close()
        pageMenuPopover.close()

        let installed = visibleExtensionsForWindow(engine.installedExtensions(for: activeTab))
        let hiddenIDs = Set(installed.map(\.id).filter { extensionsCoordinator.isHiddenFromToolbar($0) })
        let isDark = chromeController.currentTheme.prefersLightInk
        // Update toolbar slots FIRST (without refreshing the sheet) so the sheet's opening animation is never interrupted.
        applyToolbarCustomization(animated: false, isCustomizingOverride: true, refreshSheet: false)
        customizeToolbarSheet.present(extensions: installed, hiddenExtensionIDs: hiddenIDs, isDark: isDark)
        setToolbarCustomizeWobble(true)
    }

    private func setToolbarCustomizeWobble(_ active: Bool) {
        // Animate ONLY individual toolbar icon buttons/elements with slow horizontal left-right sway;
        // glass pill group containers stay completely static.
        sidebarCapsule.setCustomizeWiggle(active, basePhase: 0.00)
        backForwardCapsule.setCustomizeWiggle(active, basePhase: 0.14)
        leftCustomActionCapsule.setCustomizeWiggle(active, basePhase: 0.22)
        extensionsCoordinator.setCustomizeJiggle(active)
        rightActionCapsule.setCustomizeWiggle(active, basePhase: 0.30)
    }

    private func resolvedToolbarSide(forWindowPoint ptInWindow: NSPoint) -> ToolbarActionSide {
        let ptInToolbar = toolbarBarView.convert(ptInWindow, from: nil)
        let midX = tabAddressBar.isHidden ? toolbarBarView.bounds.midX : tabAddressBar.frame.midX
        return ptInToolbar.x < midX ? .left : .right
    }

    private func clusterView(_ cluster: ToolbarCluster) -> NSView {
        switch cluster {
        case .sidebar: return sidebarCluster
        case .backForward: return backForwardCluster
        case .privacyShield: return privacyShieldCluster
        }
    }

    private func isShowingCluster(_ cluster: ToolbarCluster) -> Bool {
        let v = clusterView(cluster)
        return !v.isHidden && v.frame.width > 1.0
    }

    /// True when the point is over one of the two action capsules (where actions are reordered, not clusters).
    private func isPointOverActionCapsule(_ ptInWindow: NSPoint) -> Bool {
        let pt = toolbarBarView.convert(ptInWindow, from: nil)
        for v in [leftCustomActionCluster, rightGlassContainer] where !v.isHidden {
            if v.frame.insetBy(dx: -6, dy: -12).contains(pt) { return true }
        }
        return false
    }

    /// Side (in front of / behind the address bar) and slot among that side's clusters for a drop at `ptInWindow`.
    private func clusterDropPlacement(forWindowPoint ptInWindow: NSPoint, moving cluster: ToolbarCluster) -> (side: ToolbarActionSide, index: Int) {
        let store = toolbarCustomizationStore
        let side = resolvedToolbarSide(forWindowPoint: ptInWindow)
        let x = toolbarBarView.convert(ptInWindow, from: nil).x
        let others = (side == .left ? store.leftClusters : store.rightClusters).filter { $0 != cluster }
        var insertAt = 0
        for (i, other) in others.enumerated() where isShowingCluster(other) && clusterView(other).frame.midX < x {
            insertAt = i + 1
        }
        return (side, insertAt)
    }

    /// Dropping the address bar re-splits the clusters around it: everything whose centre lies behind the drop point
    /// goes behind the address bar, the rest stays in front, each keeping its order.
    private func repositionAddressBar(atWindowPoint ptInWindow: NSPoint) {
        let store = toolbarCustomizationStore
        let x = toolbarBarView.convert(ptInWindow, from: nil).x
        var toRight = Set(store.rightClusters)
        for cluster in ToolbarCluster.allCases where isShowingCluster(cluster) {
            if clusterView(cluster).frame.midX > x { toRight.insert(cluster) } else { toRight.remove(cluster) }
        }
        store.splitClusters(movingToRight: toRight)
    }

    /// The action capsule holding the gap opened for a Customize Toolbar tile dragged over the toolbar.
    private var nativeSheetDropPreviewCapsule: GlassActionCapsule?

    /// Opens (or moves, or closes when `ptInWindow` is nil) a gap where a dragged movable action would land.
    private func previewNativeSheetDrop(_ id: CustomizableToolbarItemID, atWindowPoint ptInWindow: NSPoint?) {
        var target: GlassActionCapsule?
        var idx = 0
        if let pt = ptInWindow, id.isMovableAction, !toolbarCustomizationStore.isVisibleInToolbar(id) {
            let cap = resolvedToolbarSide(forWindowPoint: pt) == .left ? leftCustomActionCapsule : rightActionCapsule
            target = cap
            idx = cap.insertionVisibleIndex(forWindowPoint: pt,
                                            currentVisibleIndex: cap === nativeSheetDropPreviewCapsule ? cap.placeholderVisibleIndex : nil)
        }
        let prev = nativeSheetDropPreviewCapsule
        if target === prev, target?.placeholderVisibleIndex == idx { return }
        if let prev, prev !== target { prev.setPlaceholderVisibleIndex(nil, animated: true) }
        if let target {
            target.setPlaceholderVisibleIndex(idx, animated: true, width: target.specWidth(for: id.rawValue))
        }
        nativeSheetDropPreviewCapsule = target
        leftCustomActionCluster.isHidden = leftCustomActionCapsule.currentRequiredWidth <= 0.5
        rightGlassContainer.isHidden = rightActionCapsule.currentRequiredWidth <= 0.5
        updateToolbarExtensionConstraints(animated: true)
    }

    private func handleDropNativeToolbarItem(_ id: CustomizableToolbarItemID, atWindowPoint ptInWindow: NSPoint) {
        let store = toolbarCustomizationStore
        if id == .addressBar {
            repositionAddressBar(atWindowPoint: ptInWindow)
            applyToolbarCustomization(animated: true)
            return
        }
        if let cluster = ToolbarCluster(itemID: id), !(id == .privacyReport && isPointOverActionCapsule(ptInWindow)) {
            store.setVisible(true, for: id)
            let target = clusterDropPlacement(forWindowPoint: ptInWindow, moving: cluster)
            store.placeCluster(cluster, on: target.side, at: target.index)
            applyToolbarCustomization(animated: true)
            return
        }
        if id.isMovableAction, let cap = nativeSheetDropPreviewCapsule, let idx = cap.nativeIndexAtPlaceholder {
            // Land in the gap opened while dragging: it already has the button's width, so the button takes its
            // place in one step and nothing beside it moves.
            nativeSheetDropPreviewCapsule = nil
            let side: ToolbarActionSide = (cap === leftCustomActionCapsule) ? .left : .right
            store.placeAction(id, on: side, at: idx)
            cap.setPlaceholderVisibleIndex(nil, animated: false)
            cap.applyNativeButtonOrder((side == .left ? store.leftActionOrder : store.rightActionOrder).map(\.rawValue))
            cap.setHidden(false, for: id.rawValue, animated: false)
            if let btn = cap.button(for: id.rawValue) { ToolbarItemMotion.popIn(btn) }
            applyToolbarCustomization(animated: true)
            return
        }
        let side = resolvedToolbarSide(forWindowPoint: ptInWindow)
        if id.isMovableAction {
            let targetCapsule = (side == .left) ? leftCustomActionCapsule : rightActionCapsule
            let idx = targetCapsule.nativeInsertionIndex(forWindowPoint: ptInWindow, excludingID: id.rawValue)
            store.placeAction(id, on: side, at: idx)
        } else if id.isSpacer {
            store.addSpacer(id, on: side)
        } else {
            store.setVisible(true, for: id)
        }
        applyToolbarCustomization(animated: true)
    }

    private func beginNativeToolbarDragIfHit(_ event: NSEvent) -> Bool {
        let ptWin = event.locationInWindow
        let ptInToolbar = toolbarBarView.convert(ptWin, from: nil)
        guard toolbarBarView.bounds.contains(ptInToolbar) else { return false }

        // 1. Movable native buttons on Right Actions capsule
        if !rightGlassContainer.isHidden,
           let hit = rightActionCapsule.hitNativeButton(atWindowPoint: ptWin),
           let itemID = CustomizableToolbarItemID(rawValue: hit.id) {
            nativeToolbarDrag = NativeToolbarDragSession(
                itemID: itemID,
                originSide: .right,
                sourceCapsule: rightActionCapsule,
                sourceButtonID: hit.id,
                startWindowPoint: ptWin,
                hasStartedDragging: false,
                ghostView: nil
            )
            return true
        }

        // 2. Movable native buttons on Left Custom Actions capsule
        if !leftCustomActionCluster.isHidden,
           let hit = leftCustomActionCapsule.hitNativeButton(atWindowPoint: ptWin),
           let itemID = CustomizableToolbarItemID(rawValue: hit.id) {
            nativeToolbarDrag = NativeToolbarDragSession(
                itemID: itemID,
                originSide: .left,
                sourceCapsule: leftCustomActionCapsule,
                sourceButtonID: hit.id,
                startWindowPoint: ptWin,
                hasStartedDragging: false,
                ghostView: nil
            )
            return true
        }

        // 2b. Default standalone Privacy Report shield (draggable/removable like the other items)
        if !privacyShieldCluster.isHidden,
           privacyShieldCapsule.hitNativeButton(atWindowPoint: ptWin) != nil {
            nativeToolbarDrag = NativeToolbarDragSession(
                itemID: .privacyReport,
                originSide: nil,
                sourceCapsule: privacyShieldCapsule,
                sourceButtonID: "privacyShield",
                startWindowPoint: ptWin,
                hasStartedDragging: false,
                ghostView: nil
            )
            return true
        }

        // 3. Sidebar group
        if !sidebarCluster.isHidden,
           sidebarCapsule.hitNativeButton(atWindowPoint: ptWin) != nil {
            nativeToolbarDrag = NativeToolbarDragSession(
                itemID: .sidebar,
                originSide: nil,
                sourceCapsule: sidebarCapsule,
                sourceButtonID: "sidebar",
                startWindowPoint: ptWin,
                hasStartedDragging: false,
                ghostView: nil
            )
            return true
        }

        // 4. Back/Forward group
        if !backForwardCluster.isHidden,
           backForwardCapsule.hitNativeButton(atWindowPoint: ptWin) != nil {
            nativeToolbarDrag = NativeToolbarDragSession(
                itemID: .backForward,
                originSide: nil,
                sourceCapsule: backForwardCapsule,
                sourceButtonID: "back",
                startWindowPoint: ptWin,
                hasStartedDragging: false,
                ghostView: nil
            )
            return true
        }

        // 5. Address and Search bar
        if !tabAddressBar.isHidden {
            let ptAddr = tabAddressBar.convert(ptWin, from: nil)
            if tabAddressBar.bounds.contains(ptAddr) {
                nativeToolbarDrag = NativeToolbarDragSession(
                    itemID: .addressBar,
                    originSide: nil,
                    sourceCapsule: nil,
                    sourceButtonID: nil,
                    startWindowPoint: ptWin,
                    hasStartedDragging: false,
                    ghostView: nil
                )
                return true
            }
        }

        return false
    }

    private func makeGhostSnapshot(for itemID: CustomizableToolbarItemID) -> NSView {
        let isDark = chromeController.currentTheme.prefersLightInk
        if itemID == .addressBar {
            let pill = NSView(frame: NSRect(x: 0, y: 0, width: 220, height: 32))
            pill.wantsLayer = true
            pill.layer?.cornerRadius = 16
            pill.layer?.backgroundColor = (isDark ? NSColor.white.withAlphaComponent(0.18) : NSColor.black.withAlphaComponent(0.10)).cgColor
            let lbl = NSTextField(labelWithString: "Address and Search")
            lbl.font = NSFont.systemFont(ofSize: 11.5, weight: .medium)
            lbl.textColor = isDark ? .white : NSColor(white: 0.14, alpha: 1.0)
            lbl.sizeToFit()
            lbl.frame.origin = NSPoint(x: round((220 - lbl.bounds.width) * 0.5), y: round((32 - lbl.bounds.height) * 0.5))
            pill.addSubview(lbl)
            return pill
        }
        let iv = NSImageView(frame: NSRect(x: 0, y: 0, width: 34, height: 34))
        iv.wantsLayer = true
        iv.imageScaling = .scaleProportionallyDown
        let sym = (itemID == .backForward) ? "chevron.left.chevron.right" : itemID.symbolName
        iv.image = AssetLoader.shared.symbol(named: sym, pointSize: 18.0, weight: .medium)
        iv.contentTintColor = isDark ? .white : NSColor(white: 0.14, alpha: 1.0)
        return iv
    }

    private func continueNativeToolbarDrag(_ event: NSEvent) {
        guard var session = nativeToolbarDrag, let contentView = window?.contentView else { return }
        let ptWin = event.locationInWindow
        if !session.hasStartedDragging {
            let dist = hypot(ptWin.x - session.startWindowPoint.x, ptWin.y - session.startWindowPoint.y)
            guard dist > 5.0 else { return }
            session.hasStartedDragging = true
            let ghost = makeGhostSnapshot(for: session.itemID)
            let ptInContent = contentView.convert(ptWin, from: nil)
            ghost.frame.origin = NSPoint(
                x: round(ptInContent.x - ghost.bounds.width * 0.5),
                y: round(ptInContent.y - ghost.bounds.height * 0.5)
            )
            contentView.addSubview(ghost)
            session.ghostView = ghost
            if let cap = session.sourceCapsule, let bid = session.sourceButtonID {
                cap.setNativeButtonDragging(true, for: bid)
            } else if session.itemID == .addressBar {
                tabAddressBar.alphaValue = 0.25
            }
            NSCursor.closedHand.push()
            nativeToolbarDrag = session
        }

        guard let ghost = session.ghostView else { return }
        let ptInContent = contentView.convert(ptWin, from: nil)
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        ghost.frame.origin = NSPoint(
            x: round(ptInContent.x - ghost.bounds.width * 0.5),
            y: round(ptInContent.y - ghost.bounds.height * 0.5)
        )
        let toolbarRect = toolbarBarView.convert(toolbarBarView.bounds, to: nil)
        let outside = !toolbarRect.insetBy(dx: -24, dy: -26).contains(ptWin)
        ghost.alphaValue = outside ? 0.55 : 0.95
        CATransaction.commit()
    }

    private func endNativeToolbarDrag(_ event: NSEvent) {
        guard let session = nativeToolbarDrag else { return }
        nativeToolbarDrag = nil
        if let cap = session.sourceCapsule, let bid = session.sourceButtonID {
            cap.setNativeButtonDragging(false, for: bid)
        }
        if session.itemID == .addressBar {
            tabAddressBar.alphaValue = 1.0
        }
        if session.hasStartedDragging {
            session.ghostView?.removeFromSuperview()
            NSCursor.pop()
        } else {
            return
        }

        let ptWin = event.locationInWindow
        let toolbarRect = toolbarBarView.convert(toolbarBarView.bounds, to: nil)
        let insideToolbar = toolbarRect.insetBy(dx: -24, dy: -26).contains(ptWin)
        let store = toolbarCustomizationStore

        if !insideToolbar {
            // Dragged off the toolbar -> remove item cleanly (poof) and un-dim it in the sheet!
            store.setVisible(false, for: session.itemID)
            applyToolbarCustomization(animated: true)
            return
        }

        if session.itemID == .addressBar {
            repositionAddressBar(atWindowPoint: ptWin)
            applyToolbarCustomization(animated: true)
            return
        }
        if let cluster = ToolbarCluster(itemID: session.itemID),
           !(session.itemID == .privacyReport && isPointOverActionCapsule(ptWin)) {
            let target = clusterDropPlacement(forWindowPoint: ptWin, moving: cluster)
            store.placeCluster(cluster, on: target.side, at: target.index)
            applyToolbarCustomization(animated: true)
            return
        }

        // Released inside toolbar -> reorder or move movable actions across left/right sides
        if session.itemID.isMovableAction {
            let targetSide = resolvedToolbarSide(forWindowPoint: ptWin)
            let targetCapsule = (targetSide == .left) ? leftCustomActionCapsule : rightActionCapsule
            let targetIndex = targetCapsule.nativeInsertionIndex(forWindowPoint: ptWin, excludingID: session.itemID.rawValue)
            store.placeAction(session.itemID, on: targetSide, at: targetIndex)
            applyToolbarCustomization(animated: true)
        }
    }

    private func cancelNativeToolbarDrag() {
        guard let session = nativeToolbarDrag else { return }
        nativeToolbarDrag = nil
        if let cap = session.sourceCapsule, let bid = session.sourceButtonID {
            cap.setNativeButtonDragging(false, for: bid)
        }
        if session.itemID == .addressBar {
            tabAddressBar.alphaValue = 1.0
        }
        if session.hasStartedDragging {
            session.ghostView?.removeFromSuperview()
            NSCursor.pop()
        }
    }

    private func applyToolbarCustomization(
        animated: Bool,
        isCustomizingOverride: Bool? = nil,
        refreshSheet: Bool = true
    ) {
        let store = toolbarCustomizationStore
        let isCustomizing = isCustomizingOverride ?? customizeToolbarSheet.isPresented

        // 1. Sidebar group
        let showSidebar = store.isVisibleInToolbar(.sidebar)
        sidebarCapsule.setHidden(!showSidebar, for: "sidebar", animated: animated)
        if isPrivate {
            sidebarCapsule.setHidden(!showSidebar, for: "privateLabel", animated: animated)
        } else {
            sidebarCapsule.setHidden(!showSidebar, for: "tabGroups", animated: animated)
        }
        let sidebarHasContent = showSidebar || sidebarCapsule.hasMergedExtensions || sidebarCapsule.hasPlaceholder
        sidebarCluster.isHidden = !sidebarHasContent

        // 2. Address and Search bar
        tabAddressBar.isHidden = !store.isVisibleInToolbar(.addressBar)

        // 3. Left & Right movable action capsules (exact user-defined side + slot ordering!)
        let leftOrder = store.leftActionOrder
        let rightOrder = store.rightActionOrder
        leftCustomActionCapsule.applyNativeButtonOrder(leftOrder.map(\.rawValue), animated: animated)
        rightActionCapsule.applyNativeButtonOrder(rightOrder.map(\.rawValue), animated: animated)

        for actionID in CustomizableToolbarItemID.allMovableActions {
            let onLeft = leftOrder.contains(actionID)
            let onRight = rightOrder.contains(actionID)
            if actionID == .downloads {
                // Downloads is always visible when placed in the toolbar (left or right).
                // If the user removed it from the toolbar, show it temporarily on the right capsule
                // while a download is active or finished-but-unviewed (or while the popover is open).
                let showTempRight = !onLeft && !onRight && downloadController.needsTemporaryToolbarButton
                let showLeft = onLeft
                let showRight = onRight || showTempRight
                leftCustomActionCapsule.setHidden(!showLeft, for: actionID.rawValue, animated: animated)
                rightActionCapsule.setHidden(!showRight, for: actionID.rawValue, animated: animated)
                if showLeft, let leftBtn = leftCustomActionCapsule.button(for: "downloads") {
                    downloadController.updateAnchorButton(leftBtn, capsule: leftCustomActionCapsule)
                } else if let rightBtn = rightActionCapsule.button(for: "downloads") {
                    downloadController.updateAnchorButton(rightBtn, capsule: rightActionCapsule)
                }
            } else {
                leftCustomActionCapsule.setHidden(!onLeft, for: actionID.rawValue, animated: animated)
                rightActionCapsule.setHidden(!onRight, for: actionID.rawValue, animated: animated)
            }
        }

        let leftHasContent = leftCustomActionCapsule.currentRequiredWidth > 0.5
        leftCustomActionCluster.isHidden = !leftHasContent
        rightGlassContainer.isHidden = (rightActionCapsule.currentRequiredWidth <= 0.5)

        updateToolbarExtensionConstraints(animated: animated)

        if isCustomizing && refreshSheet {
            let installed = visibleExtensionsForWindow(engine.installedExtensions(for: activeTab))
            let hiddenIDs = Set(installed.map(\.id).filter { extensionsCoordinator.isHiddenFromToolbar($0) })
            customizeToolbarSheet.refreshState(
                extensions: installed,
                hiddenExtensionIDs: hiddenIDs,
                isDark: chromeController.currentTheme.prefersLightInk
            )
            setToolbarCustomizeWobble(true)
        }
    }

    // MARK: - Adaptive Theme & Toolbar Refresh

    private func refreshToolbarUI(animatedTabBar: Bool? = nil) {
        refreshNotifyMeForActiveTab()
        let items = tabs.enumerated().map { idx, tab -> TabPresentationItem in
            let isAct = (idx == activeTabIndex)
            return TabPresentationItem(
                id: tab.tabID,
                title: tab.title,
                url: tabLoadErrors[tab.tabID]?.failedURL ?? tab.currentURL, // failed load: show the address that failed, like Safari
                favicon: tab.favicon,
                isLoading: tab.isLoading,
                progress: tab.estimatedProgress,
                isActive: isAct,
                isPinned: pinnedTabIDs.contains(tab.tabID),
                audio: tab.isAudioMuted ? .muted : (tab.isPlayingAudio ? .playing : .none),
                isSelected: selectedTabIDs.count > 1 && selectedTabIDs.contains(tab.tabID)
            )
        }
        let layout = BrowserSettings.shared.tabLayout
        syncDistractionControlBadge()

        // Unified toolbar & tab transition: back/forward `< >` morphing (0 <-> 36 <-> 72pt), extensions,
        // and the compact tab bar glide together on one critically damped 120Hz curve with zero delayed snap.
        var animateBackForwardPop = false
        sidebarCapsule.setEnabled(!isOverviewToolbarActive, for: "sidebar")
        if isPrivate {
            sidebarCapsule.setEnabled(!isOverviewToolbarActive, for: "privateLabel")
        }
        sidebarView.setSidebarToggleEnabled(!isOverviewToolbarActive)
        let navTab = (!isOverviewToolbarActive ? pendingOverviewDestinationTabID.flatMap { id in tabs.first(where: { $0.tabID == id }) } : nil) ?? activeTab
        let store = toolbarCustomizationStore
        let backFwdVisibleInStore = store.isVisibleInToolbar(.backForward)
        let forceArrows = customizeToolbarSheet.isPresented || (layout != "compact")
        let canBack = !isOverviewToolbarActive && (navTab?.canGoBack ?? false)
        let canFwd = !isOverviewToolbarActive && (navTab?.canGoForward ?? false)
        let effectiveShowBack = !isOverviewToolbarActive && backFwdVisibleInStore && (canBack || canFwd || forceArrows)
        let effectiveShowFwd = !isOverviewToolbarActive && backFwdVisibleInStore && (canFwd || forceArrows)
        if let prev = lastAnimatedBackForwardState,
           (prev.canBack != effectiveShowBack || prev.canForward != effectiveShowFwd),
           window?.isVisible == true {
            animateBackForwardPop = true
        }
        lastAnimatedBackForwardState = (effectiveShowBack, effectiveShowFwd)
        if isOverviewToolbarActive {
            backForwardCapsule.setEnabled(false, for: "back")
            backForwardCapsule.setEnabled(false, for: "forward")
            rightActionCapsule.setEnabled(false, for: "share")
            leftCustomActionCapsule.setEnabled(false, for: "share")
        } else {
            backForwardCapsule.setEnabled(canBack, for: "back")
            backForwardCapsule.setEnabled(canFwd, for: "forward")
            let canShare = !(navTab?.isNativeInternalPage ?? true)
            rightActionCapsule.setEnabled(canShare, for: "share")
            leftCustomActionCapsule.setEnabled(canShare, for: "share")
        }
        updateToolbarExtensionConstraints(animated: animateBackForwardPop, animateToolbarChain: true) { [self] syncDuration, syncTiming in
            self.tabAddressBar.update(
                items: items,
                animated: animatedTabBar,
                synchronizedDuration: syncDuration,
                synchronizedTimingFunction: syncTiming
            )
        }
        sidebarView.update(tabs: items)
        let animateStripTransition = (animatedTabBar ?? true) && (window?.isVisible == true) && !MotionPreference.reduced
        updateSeparateTabStripVisibility(animated: animateStripTransition)
        updateVerticalTabRailVisibility(animated: animateStripTransition)
        if layout == "separate" {
            separateTabStripView.update(items: items, animated: animatedTabBar ?? true)
        }
        if layout == "vertical" {
            verticalTabRailView.update(items: items)
        }
        if tabOverviewView.isPresented || addressBarPopover.isShown || (tabs.count <= 1 && layout != "vertical") {
            tabHoverPreviewController.dismiss(animated: false)
        }
        if let active = activeTab {
            tabLastActiveAt[active.tabID] = Date()
        }
        syncWindowTitle()
        publishForegroundTabForExtensions()
    }

    /// Reports the active tab of the frontmost window to the engine (for extension popups / `chrome.tabs.query`),
    /// and refreshes THIS window's toolbar badges strictly for its own `activeTab` so per-tab badges never leak
    /// across windows.
    private func publishForegroundTabForExtensions() {
        if let window, NSApp.mainWindow == nil || NSApp.mainWindow === window {
            engine.setForegroundTab(activeTab)
        }
        let key = activeTab.map { "\($0.tabID)|\($0.isNativeInternalPage)|\($0.currentURL?.absoluteString ?? "")" } ?? "none"
        guard key != lastPublishedForegroundTabKey else { return }
        lastPublishedForegroundTabKey = key
        refreshExtensionsUI(engine.installedExtensions(for: activeTab), animated: false)
    }

    // MARK: - Chrome Web Store Extensions UI

    private func updateToolbarExtensionConstraints(
        animated rawAnimated: Bool,
        animateToolbarChain: Bool = true,
        afterLayout: ((TimeInterval?, CAMediaTimingFunction?) -> Void)? = nil
    ) {
        let animated = rawAnimated && !MotionPreference.reduced && (window?.isVisible == true) && toolbarBarView.bounds.width > 1.0
        let store = toolbarCustomizationStore
        let navTab = (!isOverviewToolbarActive ? pendingOverviewDestinationTabID.flatMap { id in tabs.first(where: { $0.tabID == id }) } : nil) ?? activeTab
        let canBack = !isOverviewToolbarActive && (navTab?.canGoBack ?? false)
        let canFwd = !isOverviewToolbarActive && (navTab?.canGoForward ?? false)
        let backFwdEnabled = !isOverviewToolbarActive && store.isVisibleInToolbar(.backForward)
        let isStandaloneLayout = BrowserSettings.shared.tabLayout != "compact"
        let forceShowDisabledArrows = customizeToolbarSheet.isPresented || isStandaloneLayout
        let hasHistory = backFwdEnabled && (canBack || canFwd || forceShowDisabledArrows)
        let hasBackForwardContent = hasHistory || backForwardCapsule.hasMergedExtensions || backForwardCapsule.hasPlaceholder
        let wasBackForwardClusterHidden = backForwardCluster.isHidden
        let isHidingCluster = !hasBackForwardContent && !wasBackForwardClusterHidden

        // Tab events (load state, favicon, title of any tab) refresh the toolbar many times while the back/forward
        // capsule animates; those calls must not snap its visibility, width, or alpha mid-animation.
        let chainAnimationInFlight = !animated && CACurrentMediaTime() < toolbarChainAnimatingUntil
        let keepClusterVisibleForPopOut = (isHidingCluster && animated && !animateToolbarChain)
            || (!hasBackForwardContent && chainAnimationInFlight && pendingBackForwardCollapseWidth != nil)
        let keepButtonsVisibleWhileDissolvingOut = isHidingCluster && animated && animateToolbarChain

        let animateButtonsInsideCluster = animated && !wasBackForwardClusterHidden && hasBackForwardContent
        let desiredHideBack: Bool
        let desiredHideForward: Bool
        if backFwdEnabled && forceShowDisabledArrows {
            desiredHideBack = false
            desiredHideForward = false
        } else if !backFwdEnabled {
            desiredHideBack = true
            desiredHideForward = true
        } else {
            let showBack = canBack || canFwd
            let showForward = canFwd
            desiredHideBack = !showBack
            desiredHideForward = !showForward
        }
        // When animating the full toolbar chain (`<` <-> `< | >`), defer `backForwardCapsule.setHidden` into the
        // unified `NSAnimationContext` AFTER `backForwardWidthConstraint` updates so `GlassActionCapsule` never
        // lays out at 72pt inside a 36pt cluster for 1-2 frames.
        let deferButtonMorphToUnifiedContext = animateButtonsInsideCluster && animateToolbarChain
        if !keepClusterVisibleForPopOut && !keepButtonsVisibleWhileDissolvingOut && !deferButtonMorphToUnifiedContext {
            backForwardCapsule.setHidden(desiredHideBack, for: "back", animated: animateButtonsInsideCluster)
            backForwardCapsule.setHidden(desiredHideForward, for: "forward", animated: animateButtonsInsideCluster)
        }
        let targetBackW: CGFloat = hasBackForwardContent
            ? (deferButtonMorphToUnifiedContext
                ? backForwardCapsule.requiredWidth(hiddenOverrides: ["back": desiredHideBack, "forward": desiredHideForward])
                : backForwardCapsule.currentRequiredWidth)
            : 0.0
        let currentBackW: CGFloat = backForwardWidthConstraint?.constant ?? 0.0
        let isShrinkingInsideCluster = animated && !animateToolbarChain && !wasBackForwardClusterHidden && hasBackForwardContent && (targetBackW < currentBackW - 0.5)

        if hasBackForwardContent {
            if animated || !chainAnimationInFlight {
                backForwardCluster.layer?.removeAnimation(forKey: "backForwardClusterPopOut")
                backForwardCluster.layer?.removeAnimation(forKey: "backForwardClusterFadeOut")
                backForwardCluster.layer?.opacity = 1.0
            }
            backForwardCluster.isHidden = false
            if animated && wasBackForwardClusterHidden {
                backForwardCluster.wantsLayer = true
                backForwardCluster.alphaValue = 0.0
            } else if !chainAnimationInFlight || animated {
                backForwardCluster.alphaValue = 1.0
            }
        } else if !animated && !chainAnimationInFlight {
            pendingBackForwardCollapseWidth = nil
            backForwardCluster.layer?.removeAnimation(forKey: "backForwardClusterPopOut")
            backForwardCluster.layer?.removeAnimation(forKey: "backForwardClusterFadeOut")
            backForwardCluster.layer?.opacity = 1.0
            backForwardCluster.isHidden = true
            backForwardCluster.alphaValue = 1.0
        }

        let effectiveBackW: CGFloat
        if keepClusterVisibleForPopOut {
            effectiveBackW = max(currentBackW, pendingBackForwardCollapseWidth ?? backForwardCapsule.currentRequiredWidth)
        } else if isShrinkingInsideCluster {
            effectiveBackW = currentBackW
        } else if chainAnimationInFlight, let held = pendingBackForwardCollapseWidth, targetBackW < held {
            effectiveBackW = held
        } else {
            if animated || !chainAnimationInFlight {
                pendingBackForwardCollapseWidth = nil
            }
            effectiveBackW = targetBackW
        }

        let w0 = extensionsCoordinator.requiredWidth(for: .afterSidebar)
        let showStandaloneShield = store.showsStandalonePrivacyShield
        privacyShieldCluster.isHidden = !showStandaloneShield
        let shieldW: CGFloat = showStandaloneShield ? SafariMetrics.glassButtonSize : 0.0
        let leftCustomW: CGFloat = leftCustomActionCluster.isHidden ? 0.0 : leftCustomActionCapsule.currentRequiredWidth
        let w1 = extensionsCoordinator.requiredWidth(for: .leftOfAddressBar)
        let w2 = extensionsCoordinator.requiredWidth(for: .rightOfAddressBar)
        let w3 = extensionsCoordinator.requiredWidth(for: .trailing)

        if !sidebarAnimating { toolbarChainSidebarOpen = isSidebarOpen }
        rebuildToolbarChain()

        var widths: [ObjectIdentifier: CGFloat] = [:]
        widths[ObjectIdentifier(extensionsCoordinator.capsule(for: .afterSidebar))] = w0
        widths[ObjectIdentifier(backForwardCluster)] = effectiveBackW
        widths[ObjectIdentifier(privacyShieldCluster)] = shieldW
        widths[ObjectIdentifier(leftCustomActionCluster)] = leftCustomW
        widths[ObjectIdentifier(extensionsCoordinator.capsule(for: .leftOfAddressBar))] = w1
        widths[ObjectIdentifier(extensionsCoordinator.capsule(for: .rightOfAddressBar))] = w2
        widths[ObjectIdentifier(rightGlassContainer)] = rightGlassContainer.isHidden ? 0.0 : 1.0
        widths[ObjectIdentifier(extensionsCoordinator.capsule(for: .trailing))] = w3
        chainWidths.merge(widths) { _, new in new }

        let addrLeading: CGFloat = 10.0 + store.leftSpacerExtraWidth
        let addrTrailing: CGFloat = -(10.0 + store.rightSpacerExtraWidth)

        let apply = { [self] (animator: Bool) in
            func set(_ c: NSLayoutConstraint?, _ v: CGFloat) {
                if animator { c?.animator().constant = v } else { c?.constant = v }
            }
            set(afterSidebarExtWidthConstraint, w0)
            set(backForwardWidthConstraint, effectiveBackW)
            set(privacyShieldWidthConstraint, shieldW)
            set(leftCustomActionWidthConstraint, leftCustomW)
            set(leftExtWidthConstraint, w1)
            set(tabAddressBarLeadingConstraint, addrLeading)
            set(tabAddressBarTrailingConstraint, addrTrailing)
            set(rightExtWidthConstraint, w2)
            set(trailingExtWidthConstraint, w3)
            applyToolbarChainConstants(animated: animator)
        }

        let snapToolbarChain = { [self] in
            NSAnimationContext.beginGrouping()
            NSAnimationContext.current.duration = 0
            NSAnimationContext.current.allowsImplicitAnimation = false
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            if afterLayout != nil {
                tabAddressBar.suppressNextBoundsLayout = true
            }
            apply(false)
            if self.toolbarBarView.bounds.width > 1.0 {
                self.toolbarBarView.layoutSubtreeIfNeeded()
            }
            if afterLayout != nil {
                tabAddressBar.suppressNextBoundsLayout = false
            }
            CATransaction.commit()
            NSAnimationContext.endGrouping()
            afterLayout?(nil, nil)
        }

        if animated && !animateToolbarChain {
            // Keep back/forward button show/hide animations, while snapping surrounding toolbar elements
            // without sliding animation (and preserving tabAddressBar's own tab-switch animations).
            backForwardAnimToken &+= 1
            let token = backForwardAnimToken
            if keepClusterVisibleForPopOut {
                pendingBackForwardCollapseWidth = effectiveBackW
                let duration: TimeInterval = 0.14
                toolbarChainAnimatingUntil = CACurrentMediaTime() + duration
                snapToolbarChain()
                backForwardCluster.wantsLayer = true
                NSAnimationContext.runAnimationGroup({ ctx in
                    ctx.duration = duration
                    ctx.timingFunction = CAMediaTimingFunction(name: .easeIn)
                    ctx.allowsImplicitAnimation = false
                    self.backForwardCluster.animator().alphaValue = 0.0
                }, completionHandler: { [weak self] in
                    guard let self, self.backForwardAnimToken == token else { return }
                    self.pendingBackForwardCollapseWidth = nil
                    self.toolbarChainAnimatingUntil = 0
                    self.backForwardCluster.layer?.removeAnimation(forKey: "backForwardClusterPopOut")
                    self.backForwardCluster.isHidden = true
                    self.backForwardCluster.alphaValue = 1.0
                    self.backForwardCapsule.setHidden(true, for: "back", animated: false)
                    self.backForwardCapsule.setHidden(true, for: "forward", animated: false)
                    NSAnimationContext.beginGrouping()
                    NSAnimationContext.current.duration = 0
                    NSAnimationContext.current.allowsImplicitAnimation = false
                    CATransaction.begin()
                    CATransaction.setDisableActions(true)
                    self.backForwardWidthConstraint?.constant = 0.0
                    self.chainWidths[ObjectIdentifier(self.backForwardCluster)] = 0.0
                    self.applyToolbarChainConstants(animated: false)
                    if self.toolbarBarView.bounds.width > 1.0 {
                        self.toolbarBarView.layoutSubtreeIfNeeded()
                    }
                    CATransaction.commit()
                    NSAnimationContext.endGrouping()
                })
                if let layer = backForwardCluster.layer {
                    let cx = max(18.0, backForwardCluster.bounds.midX)
                    let cy = max(18.0, backForwardCluster.bounds.midY)
                    var toT = CATransform3DIdentity
                    toT = CATransform3DTranslate(toT, cx, cy, 0)
                    toT = CATransform3DScale(toT, 0.65, 0.65, 1.0)
                    toT = CATransform3DTranslate(toT, -cx, -cy, 0)
                    let shrink = CABasicAnimation(keyPath: "transform")
                    shrink.preferFullRefreshRate()
                    shrink.fromValue = NSValue(caTransform3D: CATransform3DIdentity)
                    shrink.toValue = NSValue(caTransform3D: toT)
                    shrink.duration = duration
                    shrink.timingFunction = CAMediaTimingFunction(name: .easeIn)
                    layer.add(shrink, forKey: "backForwardClusterPopOut")
                }
            } else if hasBackForwardContent && wasBackForwardClusterHidden {
                pendingBackForwardCollapseWidth = nil
                let duration: TimeInterval = 0.22
                let timing = SafariMetrics.tabReflowTimingFunction()
                toolbarChainAnimatingUntil = CACurrentMediaTime() + duration
                snapToolbarChain()
                backForwardCluster.wantsLayer = true
                NSAnimationContext.runAnimationGroup({ ctx in
                    ctx.duration = duration
                    ctx.timingFunction = timing
                    ctx.allowsImplicitAnimation = false
                    self.backForwardCluster.animator().alphaValue = 1.0
                })
                if let layer = backForwardCluster.layer {
                    let cx = max(18.0, backForwardCluster.bounds.midX)
                    let cy = max(18.0, backForwardCluster.bounds.midY)
                    var fromT = CATransform3DIdentity
                    fromT = CATransform3DTranslate(fromT, cx, cy, 0)
                    fromT = CATransform3DScale(fromT, 0.55, 0.55, 1.0)
                    fromT = CATransform3DTranslate(fromT, -cx, -cy, 0)
                    let spring = CASpringAnimation(keyPath: "transform")
                    spring.preferFullRefreshRate()
                    spring.mass = 1.0
                    spring.stiffness = 460.0
                    spring.damping = 28.0
                    spring.initialVelocity = 0.0
                    spring.fromValue = NSValue(caTransform3D: fromT)
                    spring.toValue = NSValue(caTransform3D: CATransform3DIdentity)
                    spring.duration = spring.settlingDuration
                    layer.add(spring, forKey: "backForwardClusterPopIn")
                }
            } else if isShrinkingInsideCluster {
                pendingBackForwardCollapseWidth = effectiveBackW
                let duration: TimeInterval = 0.16
                toolbarChainAnimatingUntil = CACurrentMediaTime() + duration
                snapToolbarChain()
                DispatchQueue.main.asyncAfter(deadline: .now() + duration) { [weak self] in
                    guard let self, self.backForwardAnimToken == token else { return }
                    self.pendingBackForwardCollapseWidth = nil
                    self.toolbarChainAnimatingUntil = 0
                    let finalW = self.backForwardCapsule.currentRequiredWidth
                    NSAnimationContext.beginGrouping()
                    NSAnimationContext.current.duration = 0
                    NSAnimationContext.current.allowsImplicitAnimation = false
                    CATransaction.begin()
                    CATransaction.setDisableActions(true)
                    self.backForwardWidthConstraint?.constant = finalW
                    self.chainWidths[ObjectIdentifier(self.backForwardCluster)] = finalW
                    self.applyToolbarChainConstants(animated: false)
                    if self.toolbarBarView.bounds.width > 1.0 {
                        self.toolbarBarView.layoutSubtreeIfNeeded()
                    }
                    CATransaction.commit()
                    NSAnimationContext.endGrouping()
                }
            } else {
                pendingBackForwardCollapseWidth = nil
                if targetBackW > currentBackW + 0.5 {
                    toolbarChainAnimatingUntil = CACurrentMediaTime() + 0.22
                }
                snapToolbarChain()
            }
        } else if animated {
            backForwardAnimToken &+= 1
            let token = backForwardAnimToken
            pendingBackForwardCollapseWidth = nil
            let duration: TimeInterval = SafariMetrics.tabSwitchTransitionDuration
            let timing = SafariMetrics.tabReflowTimingFunction()
            toolbarChainAnimatingUntil = CACurrentMediaTime() + duration
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = duration
                ctx.timingFunction = timing
                ctx.allowsImplicitAnimation = true
                // Final constants + ONE layout pass inside the implicit context: every toolbar cluster and the
                // compact tab bar glide smoothly together on the GPU in 120Hz lockstep (zero delayed snap).
                if afterLayout != nil {
                    tabAddressBar.suppressNextBoundsLayout = true
                } else {
                    tabAddressBar.animateNextWidthChange(duration: duration, timingFunction: timing)
                }
                apply(false)
                if deferButtonMorphToUnifiedContext {
                    self.backForwardCapsule.setHidden(desiredHideBack, for: "back", animated: true, insideEnclosingAnimation: true)
                    self.backForwardCapsule.setHidden(desiredHideForward, for: "forward", animated: true, insideEnclosingAnimation: true)
                }
                self.toolbarBarView.layoutSubtreeIfNeeded()
                if let afterLayout {
                    tabAddressBar.suppressNextBoundsLayout = false
                    afterLayout(duration, timing)
                }
                if hasBackForwardContent && wasBackForwardClusterHidden {
                    self.backForwardCluster.animator().alphaValue = 1.0
                }
            }, completionHandler: { [weak self] in
                guard let self, self.backForwardAnimToken == token else { return }
                self.toolbarChainAnimatingUntil = 0
                if (self.backForwardWidthConstraint?.constant ?? 0) <= 0.5 {
                    self.backForwardCluster.layer?.removeAnimation(forKey: "backForwardClusterPopOut")
                    self.backForwardCluster.layer?.removeAnimation(forKey: "backForwardClusterFadeOut")
                    self.backForwardCluster.layer?.opacity = 1.0
                    self.backForwardCluster.isHidden = true
                    self.backForwardCluster.alphaValue = 1.0
                    self.backForwardCapsule.setHidden(true, for: "back", animated: false)
                    self.backForwardCapsule.setHidden(true, for: "forward", animated: false)
                }
            })
            if hasBackForwardContent && wasBackForwardClusterHidden, let layer = backForwardCluster.layer {
                layer.removeAnimation(forKey: "backForwardClusterPopOut")
                layer.removeAnimation(forKey: "backForwardClusterFadeOut")
                layer.opacity = 1.0
                // Anchor slightly toward left edge so `< >` blooms cleanly beside Sidebar without poking Extensions
                let cx = max(10.0, backForwardCluster.bounds.width * 0.25)
                let cy = max(18.0, backForwardCluster.bounds.midY)
                var fromT = CATransform3DIdentity
                fromT = CATransform3DTranslate(fromT, cx, cy, 0)
                fromT = CATransform3DScale(fromT, 0.84, 0.84, 1.0)
                fromT = CATransform3DTranslate(fromT, -cx, -cy, 0)
                let spring = CASpringAnimation(keyPath: "transform")
                spring.preferFullRefreshRate()
                spring.mass = 1.0
                spring.stiffness = 620.0
                spring.damping = 49.8
                spring.initialVelocity = 0.0
                spring.fromValue = NSValue(caTransform3D: fromT)
                spring.toValue = NSValue(caTransform3D: CATransform3DIdentity)
                spring.duration = spring.settlingDuration
                layer.add(spring, forKey: "backForwardClusterPopIn")
            } else if isHidingCluster, let layer = backForwardCluster.layer {
                // Swift 100ms dissolve-out ahead of gliding Extensions so they never collide visually
                let fade = CABasicAnimation(keyPath: "opacity")
                fade.preferFullRefreshRate()
                fade.fromValue = layer.presentation()?.opacity ?? layer.opacity
                fade.toValue = 0.0
                fade.duration = 0.10
                fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
                fade.fillMode = .forwards
                fade.isRemovedOnCompletion = false
                layer.opacity = 0.0
                layer.add(fade, forKey: "backForwardClusterFadeOut")

                let cx = max(10.0, backForwardCluster.bounds.width * 0.25)
                let cy = max(18.0, backForwardCluster.bounds.midY)
                var toT = CATransform3DIdentity
                toT = CATransform3DTranslate(toT, cx, cy, 0)
                toT = CATransform3DScale(toT, 0.84, 0.84, 1.0)
                toT = CATransform3DTranslate(toT, -cx, -cy, 0)
                let shrink = CABasicAnimation(keyPath: "transform")
                shrink.preferFullRefreshRate()
                shrink.fromValue = NSValue(caTransform3D: CATransform3DIdentity)
                shrink.toValue = NSValue(caTransform3D: toT)
                shrink.duration = 0.12
                shrink.timingFunction = CAMediaTimingFunction(name: .easeOut)
                layer.add(shrink, forKey: "backForwardClusterPopOut")
            }
        } else {
            if let afterLayout {
                tabAddressBar.suppressNextBoundsLayout = true
                apply(false)
                if self.toolbarBarView.bounds.width > 1.0 {
                    self.toolbarBarView.layoutSubtreeIfNeeded()
                }
                tabAddressBar.suppressNextBoundsLayout = false
                afterLayout(nil, nil)
            } else {
                apply(false)
            }
        }
    }

    // MARK: - Toolbar chain (clusters on either side of the address bar)

    private func chainNode(_ view: NSView) -> ToolbarChainNode {
        ToolbarChainNode(key: ObjectIdentifier(view), leading: view.leadingAnchor, trailing: view.trailingAnchor)
    }

    private func chainNodes(for cluster: ToolbarCluster) -> [ToolbarChainNode] {
        switch cluster {
        case .sidebar:
            return [
                ToolbarChainNode(key: ObjectIdentifier(sidebarSlotGuide), leading: sidebarSlotGuide.leadingAnchor, trailing: sidebarSlotGuide.trailingAnchor),
                chainNode(extensionsCoordinator.capsule(for: .afterSidebar))
            ]
        case .backForward: return [chainNode(backForwardCluster)]
        case .privacyShield: return [chainNode(privacyShieldCluster)]
        }
    }

    /// Re-links the toolbar as `[left clusters][left actions][left ext] ADDRESS [right ext][right actions][trailing
    /// ext][right clusters]`. Cheap no-op unless the user's cluster placement changed.
    private func rebuildToolbarChain() {
        let store = toolbarCustomizationStore
        let signature = (store.leftClusters.map(\.rawValue) + ["|"] + store.rightClusters.map(\.rawValue)).joined(separator: ",")
        guard signature != chainSignature else { return }
        chainSignature = signature

        NSLayoutConstraint.deactivate(toolbarChainConstraints)
        toolbarChainConstraints.removeAll()

        let left = store.leftClusters.flatMap { chainNodes(for: $0) }
            + [chainNode(leftCustomActionCluster), chainNode(extensionsCoordinator.capsule(for: .leftOfAddressBar))]
        let right = [
            chainNode(extensionsCoordinator.capsule(for: .rightOfAddressBar)),
            chainNode(rightGlassContainer),
            chainNode(extensionsCoordinator.capsule(for: .trailing))
        ] + store.rightClusters.flatMap { chainNodes(for: $0) }
        chainLeftNodes = left
        chainRightNodes = right

        var constraints: [NSLayoutConstraint] = []
        let origin = left[0].leading.constraint(equalTo: toolbarBarView.leadingAnchor, constant: SafariMetrics.leftGroup1StartX)
        chainLeftOriginConstraint = origin
        constraints.append(origin)

        chainLeftGapConstraints = (1..<left.count).map { left[$0].leading.constraint(equalTo: left[$0 - 1].trailing, constant: 0) }
        constraints += chainLeftGapConstraints

        let addrLeading = tabAddressBar.leadingAnchor.constraint(equalTo: left[left.count - 1].trailing, constant: tabAddressBarLeadingConstraint?.constant ?? 10)
        let addrTrailing = tabAddressBar.trailingAnchor.constraint(equalTo: right[0].leading, constant: tabAddressBarTrailingConstraint?.constant ?? -10)
        tabAddressBarLeadingConstraint = addrLeading
        tabAddressBarTrailingConstraint = addrTrailing
        constraints += [addrLeading, addrTrailing]

        chainRightGapConstraints = (0..<(right.count - 1)).map { right[$0].trailing.constraint(equalTo: right[$0 + 1].leading, constant: 0) }
        constraints += chainRightGapConstraints

        let edge = right[right.count - 1].trailing.constraint(equalTo: toolbarBarView.trailingAnchor, constant: -SafariMetrics.rightGroupTrailingMargin)
        chainRightEdgeConstraint = edge
        constraints.append(edge)

        toolbarChainConstraints = constraints
        NSLayoutConstraint.activate(constraints)
        applyToolbarChainConstants(animated: false)
    }

    /// Writes the gap constants of the current chain from the last known item widths.
    private func applyToolbarChainConstants(animated: Bool) {
        let gap = SafariMetrics.leftGroupInterGap
        let sidebarW: CGFloat = toolbarChainSidebarOpen ? 0.0 : effectiveSidebarCapsuleWidth
        chainWidths[ObjectIdentifier(sidebarSlotGuide)] = sidebarW
        func set(_ c: NSLayoutConstraint?, _ v: CGFloat) {
            guard let c, abs(c.constant - v) > 0.001 else { return }
            if animated { c.animator().constant = v } else { c.constant = v }
        }
        func width(_ n: ToolbarChainNode) -> CGFloat { chainWidths[n.key] ?? 0.0 }

        set(sidebarSlotWidthConstraint, sidebarW)
        set(chainLeftOriginConstraint, toolbarChainSidebarOpen ? 8.0 : SafariMetrics.leftGroup1StartX)
        var anyVisibleBefore = false
        for (i, node) in chainLeftNodes.enumerated() {
            let visible = width(node) > 0.5
            if i >= 1, i - 1 < chainLeftGapConstraints.count {
                set(chainLeftGapConstraints[i - 1], (visible && anyVisibleBefore) ? gap : 0.0)
            }
            if visible { anyVisibleBefore = true }
        }
        for k in 0..<chainRightGapConstraints.count {
            let visible = width(chainRightNodes[k]) > 0.5
            let anyVisibleAfter = chainRightNodes[(k + 1)...].contains { width($0) > 0.5 }
            set(chainRightGapConstraints[k], (visible && anyVisibleAfter) ? -gap : 0.0)
        }
    }

    /// Where the first non-sidebar item on the left sits while the sidebar pane is closed.
    private var closedLeftChainLeading: CGFloat {
        let sidebarOnLeft = toolbarCustomizationStore.clusterSide(.sidebar) == .left
        return SafariMetrics.leftGroup1StartX + (sidebarOnLeft ? effectiveSidebarCapsuleWidth + SafariMetrics.leftGroupInterGap : 0.0)
    }

    /// Left-chain views that slide with the sidebar pane (everything except the sidebar toggle itself).
    private var chainLeftSlidingViews: [NSView] {
        var views: [NSView] = []
        for cluster in toolbarCustomizationStore.leftClusters {
            switch cluster {
            case .sidebar: views.append(extensionsCoordinator.capsule(for: .afterSidebar))
            case .backForward: views.append(backForwardCluster)
            case .privacyShield: views.append(privacyShieldCluster)
            }
        }
        views.append(leftCustomActionCluster)
        views.append(extensionsCoordinator.capsule(for: .leftOfAddressBar))
        return views
    }

    private var pendingExtensionsRefreshWorkItem: DispatchWorkItem?
    private var lastAppliedExtensionIDs: [String] = []
    private var lastAppliedExtensionDigest: String = ""

    private func extensionsDigest(_ extensions: [BrowserExtensionItem]) -> String {
        extensions.map {
            let colorDesc = $0.badgeColor?.description ?? ""
            return "\($0.id)|\($0.name)|\($0.version)|\($0.badgeText ?? "")|\(colorDesc)|\($0.enabled)|\($0.allowInPrivate)"
        }.joined(separator: ";")
    }

    private func scheduleCoalescedExtensionsRefresh(_ extensions: [BrowserExtensionItem]) {
        let ids = extensions.map(\.id)
        let digest = extensionsDigest(extensions)
        if ids == lastAppliedExtensionIDs {
            // Skip identical refreshes completely, and coalesce rapid uBlock badge count storms (150ms)
            // so tracker-heavy infinite scroll never spams main-thread CATransactions and Auto Layout.
            if digest == lastAppliedExtensionDigest { return }
            pendingExtensionsRefreshWorkItem?.cancel()
            let work = DispatchWorkItem { [weak self] in
                guard let self else { return }
                self.pendingExtensionsRefreshWorkItem = nil
                self.refreshExtensionsUI(extensions, animated: false)
            }
            pendingExtensionsRefreshWorkItem = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.15, execute: work)
            return
        }
        pendingExtensionsRefreshWorkItem?.cancel()
        pendingExtensionsRefreshWorkItem = nil
        refreshExtensionsUI(extensions)
    }

    func refreshExtensionsForActiveTab(animated: Bool = true) {
        refreshExtensionsUI(engine.installedExtensions(for: activeTab), animated: animated)
    }

    internal var renderedToolbarExtensions: [BrowserExtensionItem] {
        extensionsCoordinator.allCapsules.flatMap(\.extensions)
    }

    func refreshExtensionsUI(_ extensions: [BrowserExtensionItem], animated: Bool = true) {
        lastAppliedExtensionIDs = extensions.map(\.id)
        lastAppliedExtensionDigest = extensionsDigest(extensions)
        let prevWidths = ExtensionToolbarZone.allCases.map { extensionsCoordinator.requiredWidth(for: $0) }
        let visibleExtensions = visibleExtensionsForWindow(extensions)
        extensionsCoordinator.update(extensions: visibleExtensions)
        extensionsCoordinator.apply(theme: chromeController.currentTheme, animated: false)
        let newWidths = ExtensionToolbarZone.allCases.map { extensionsCoordinator.requiredWidth(for: $0) }
        if prevWidths != newWidths {
            updateToolbarExtensionConstraints(animated: animated)
        }
        if customizeToolbarSheet.isPresented {
            let hiddenIDs = Set(visibleExtensions.map(\.id).filter { extensionsCoordinator.isHiddenFromToolbar($0) })
            customizeToolbarSheet.refreshState(
                extensions: visibleExtensions,
                hiddenExtensionIDs: hiddenIDs,
                isDark: chromeController.currentTheme.prefersLightInk
            )
        }
    }

    func openChromeWebStore() {
        guard let url = URL(string: "https://chromewebstore.google.com") else { return }
        if activeTab?.isStartPage == true {
            navigateActiveTab(to: url)
        } else {
            createNewTab(url: url, activate: true)
        }
    }

    func showManageExtensionsPopover(relativeTo anchor: NSView? = nil, selectingExtensionID: String? = nil) {
        extensionPopoverController.close()
        if let appDelegate = NSApp.delegate as? AppDelegate {
            appDelegate.showSettingsWindow(pane: .extensions, selectingExtensionID: selectingExtensionID)
            return
        }
        let targetAnchor: NSView = anchor
            ?? extensionsCoordinator.firstVisibleCapsule()
            ?? sidebarCluster
        extensionPopoverController.showManageExtensionsPopover(
            relativeTo: targetAnchor,
            extensions: visibleExtensionsForWindow(engine.installedExtensions(for: activeTab)),
            isDark: chromeController.currentTheme.prefersLightInk,
            isHiddenInToolbar: { [weak self] id in
                self?.extensionsCoordinator.isHiddenFromToolbar(id) ?? false
            }
        )
    }

    func showDescribeExtension() {
        guard !isPrivate, engine.isRealChromium else { return }
        if let preview = pendingDescribedExtension {
            editDescribedExtension(preview.draft, installedID: preview.installedID, editingPreview: true)
            return
        }
        let content = DescribeExtensionView(
            currentHost: DescribedExtension.host(for: activeTab?.currentURL),
            onCancel: { [weak self] in self?.closeDescribedExtensionSheet() },
            onSettings: {
                (NSApp.delegate as? AppDelegate)?.showSettingsWindow(pane: .ai)
            },
            onReady: { [weak self] draft in
                self?.closeDescribedExtensionSheet()
                self?.previewDescribedExtension(draft, installedID: nil)
            }
        )
        showDescribedExtensionSheet(content, size: NSSize(width: 382, height: 590))
    }

    func showDescribedExtensionEditor(for item: BrowserExtensionItem) {
        guard let draft = DescribedExtensionDraft.read(at: item.installPath) else { return }
        editDescribedExtension(draft, installedID: item.id, editingPreview: false)
    }

    private func editDescribedExtension(
        _ draft: DescribedExtensionDraft, installedID: String?, editingPreview: Bool
    ) {
        guard !isPrivate, !describedExtensionInstallInProgress else { return }
        let editor = DescribedExtensionEditor(
            draft: draft, installed: installedID != nil && !editingPreview,
            onCancel: { [weak self] in self?.closeDescribedExtensionSheet() },
            onSave: { [weak self] edited, change in
                guard let self else { return }
                try edited.plan.validate()
                if !change.isEmpty {
                    let plan = try await DescribedExtensionProvider.selected.generate(
                        description: change,
                        currentHost: edited.plan.sites.first,
                        prior: edited.plan
                    )
                    try Task.checkCancellation()
                    self.previewDescribedExtension(DescribedExtensionDraft(plan: plan, prior: edited), installedID: installedID)
                } else if editingPreview {
                    self.previewDescribedExtension(edited, installedID: installedID)
                } else if edited != draft, let installedID {
                    _ = try await DescribedExtensionInstallation.install(edited, replacing: installedID, in: self.engine)
                    self.refreshExtensionsForActiveTab()
                }
                self.closeDescribedExtensionSheet()
            },
            onDelete: { [weak self] in
                guard let self else { return }
                if let installedID, !editingPreview {
                    try await DescribedExtensionInstallation.delete(draft, extensionID: installedID, in: self.engine)
                    if self.pendingDescribedExtension?.installedID == installedID {
                        self.pendingDescribedExtension = nil
                        self.renderDescribedExtensionBanner()
                    }
                    self.refreshExtensionsForActiveTab()
                } else {
                    self.pendingDescribedExtension = nil
                    self.renderDescribedExtensionBanner()
                }
                self.closeDescribedExtensionSheet()
            }
        )
        showDescribedExtensionSheet(editor, size: NSSize(width: 410, height: 475))
    }

    private func showDescribedExtensionSheet<Content: View>(_ content: Content, size: NSSize) {
        guard let parent = window, parent.attachedSheet == nil else { return }
        dismissAddressBarPopover()
        extensionPopoverController.close()
        let sheet = NSWindow(contentRect: NSRect(origin: .zero, size: size),
                             styleMask: [.titled, .fullSizeContentView], backing: .buffered, defer: false)
        sheet.titleVisibility = .hidden
        sheet.titlebarAppearsTransparent = true
        sheet.isReleasedWhenClosed = false
        let host = NSHostingController(rootView: content)
        host.sizingOptions = []
        sheet.contentViewController = host
        sheet.setContentSize(size)
        describedExtensionSheet = sheet
        parent.beginSheet(sheet) { [weak self] _ in
            if self?.describedExtensionSheet === sheet { self?.describedExtensionSheet = nil }
        }
    }

    private func closeDescribedExtensionSheet() {
        guard let sheet = describedExtensionSheet else { return }
        window?.endSheet(sheet)
        sheet.orderOut(nil)
    }

    private func previewDescribedExtension(_ draft: DescribedExtensionDraft, installedID: String?) {
        pendingDescribedExtension = (draft, installedID)
        describedExtensionInstallError = nil
        renderDescribedExtensionBanner()
    }

    private func renderDescribedExtensionBanner() {
        describedExtensionBanner.subviews.forEach { $0.removeFromSuperview() }
        if let preview = pendingDescribedExtension {
            let host = NSHostingView(rootView: DescribedExtensionBanner(
                draft: preview.draft, installing: describedExtensionInstallInProgress,
                error: describedExtensionInstallError,
                onEdit: { [weak self] in
                    self?.editDescribedExtension(preview.draft, installedID: preview.installedID, editingPreview: true)
                },
                onTry: { [weak self] in self?.tryDescribedExtension() },
                onDismiss: { [weak self] in
                    self?.pendingDescribedExtension = nil
                    self?.renderDescribedExtensionBanner()
                }
            ))
            host.sizingOptions = []
            host.translatesAutoresizingMaskIntoConstraints = false
            describedExtensionBanner.addSubview(host)
            NSLayoutConstraint.activate([
                host.leadingAnchor.constraint(equalTo: describedExtensionBanner.leadingAnchor),
                host.trailingAnchor.constraint(equalTo: describedExtensionBanner.trailingAnchor),
                host.topAnchor.constraint(equalTo: describedExtensionBanner.topAnchor),
                host.bottomAnchor.constraint(equalTo: describedExtensionBanner.bottomAnchor)
            ])
        }
        updateSetupBannerLayout()
    }

    private func updateSetupBannerLayout() {
        let describedVisible = pendingDescribedExtension != nil && !isHTMLFullscreenActive
        let notifyVisible = !isNotifyMeBannerDismissed && displayedNotifyMeTask != nil && !isHTMLFullscreenActive
        let problemVisible = (pageProblemBanner.kind != nil) && !isHTMLFullscreenActive
        let describedHeight: CGFloat = describedVisible ? 58 : 0
        let notifyHeight: CGFloat = notifyVisible ? NotifyMeBanner.height : 0
        let problemHeight: CGFloat = problemVisible ? PageProblemBannerView.barHeight : 0
        describedExtensionBanner.isHidden = !describedVisible
        notifyMeBanner.isHidden = !notifyVisible
        pageProblemBanner.isHidden = !problemVisible
        guard describedExtensionBannerHeight?.constant != describedHeight ||
                notifyMeBannerHeight?.constant != notifyHeight ||
                pageProblemBannerHeight?.constant != problemHeight else { return }
        describedExtensionBannerHeight?.constant = describedHeight
        notifyMeBannerHeight?.constant = notifyHeight
        pageProblemBannerHeight?.constant = problemHeight
        toolbarFrostView.topBarHeight = SafariMetrics.toolbarHeight + chromeRowsAboveFindBar
        toolbarFrostHeightConstraint?.constant = ToolbarGlassView.activeTotalHeight + glassChromeRowsHeight
        tabOverviewView.toolbarTopInsetPoints = toolbarStackHeight
        tabOverviewTopConstraint?.constant = toolbarStackHeight
        webViewportScrollerTopConstraint?.constant = webPageTopInset
        startPageView.setExtraTopInset(extraChromeRowsHeight, animated: false)
        mainPaneView.layoutSubtreeIfNeeded()
        syncAndRedrawTabsAfterLayoutChange()
    }

    private func showNotifyMe(expectedID: UUID? = nil) {
        guard !isPrivate, engine.isRealChromium, let window, window.attachedSheet == nil,
              notifyMeModal == nil, let tab = activeTab, let url = NotifyMeTask.pageURL(tab.currentURL) else { return }
        let task = NotifyMeService.shared.task(for: url)
        if let expectedID, task?.id != expectedID { return }
        if isNotifyMeBannerDismissed {
            isNotifyMeBannerDismissed = false
            updateSetupBannerLayout()
        }
        pageMenuPopover.close()
        dismissAddressBarPopover(animated: false)
        extensionPopoverController.close()
        let content = NotifyMeView(
            task: task,
            onCancel: { [weak self] in self?.closeNotifyMe() },
            onDone: { [weak self] in self?.closeNotifyMe() },
            onDelete: { [weak self, weak tab] reminder in
                guard let tab, self?.activeTab === tab, tab.currentURL == url, self?.notifyMePage?.url == url,
                      self?.notifyMePage?.tabID == tab.tabID else { throw NotifyMePage.targetNotFound }
                try NotifyMeService.shared.delete(reminder)
            },
            onSave: { [weak self, weak tab] prompt, schedule in
                guard let tab, self?.activeTab === tab, tab.currentURL == url else {
                    throw NotifyMePage.targetNotFound
                }
                _ = try await NotifyMeService.shared.save(
                    prompt: prompt, schedule: schedule, on: tab, url: url, editing: task,
                    authorizeAI: { [weak self] destination in
                        await self?.requestNotifyMeAIConsent(for: url, destination: destination) ?? false
                    }
                )
            }
        )
        // Same window sheet as Describe an Extension (slides out of the toolbar and back). The sheet follows the
        // view's fitted height, so expanding the schedule grows it.
        let host = NSHostingController(rootView: content)
        host.sizingOptions = [.preferredContentSize]
        let sheet = NSWindow(contentRect: NSRect(origin: .zero, size: host.view.fittingSize),
                             styleMask: [.titled, .fullSizeContentView], backing: .buffered, defer: false)
        sheet.titleVisibility = .hidden
        sheet.titlebarAppearsTransparent = true
        sheet.isReleasedWhenClosed = false
        sheet.appearance = NSAppearance(named: .aqua)
        sheet.contentViewController = host
        notifyMePage = (tab.tabID, url)
        notifyMeModal = sheet
        window.beginSheet(sheet) { [weak self] _ in
            guard let self, self.notifyMeModal === sheet else { return }
            self.notifyMeModal = nil
            self.notifyMePage = nil
        }
    }

    /// Debug hook (SAFARIUM_SCROLL_DEBUG): the context menu's Look Up on the active page's selection.
    var debugForegroundWebTab: SXBrowserTab? { (activeTab as? ChromiumTabAdapter)?.foregroundWebTab }

    func debugLookUp(text: String, at point: NSPoint) {
        (activeTab as? ChromiumTabAdapter)?.showLookUp(forSelectedText: text, at: point)
    }

    /// Debug hook (SAFARIUM_SCROLL_DEBUG): opens or closes Notify Me for the active page.
    func debugNotifyMe(open: Bool) {
        if open { showNotifyMe() } else { closeNotifyMe() }
    }

    private func requestNotifyMeAIConsent(for url: URL, destination: NotifyMeAIDestination) async -> Bool {
        guard let sheet = notifyMeModal, sheet.attachedSheet == nil, notifyMePage?.url == url else { return false }
        let alert = NSAlert()
        alert.messageText = "Allow AI to check this alert?"
        alert.informativeText = "This alert requires AI to interpret the page. Each scheduled check will send your alert description and relevant page text from \(url.host ?? "this website") to \(destination.displayName)."
        alert.addButton(withTitle: "Allow")
        alert.addButton(withTitle: "Don’t Allow").keyEquivalent = "\u{1b}"
        return await withCheckedContinuation { continuation in
            alert.beginSheetModal(for: sheet) { response in
                continuation.resume(returning: response == .alertFirstButtonReturn)
            }
        }
    }

    private func closeNotifyMe(restoreFocus: Bool = true) {
        guard let sheet = notifyMeModal else { return }
        notifyMePage = nil
        notifyMeModal = nil
        if let consent = sheet.attachedSheet { sheet.endSheet(consent, returnCode: .cancel) }
        window?.endSheet(sheet)
        sheet.orderOut(nil)
        if restoreFocus { activeTab?.focusWebContent() }
    }

    @objc private func notifyMeTasksDidChange(_ notification: Notification) {
        refreshNotifyMeForActiveTab(forceRender: true)
    }

    private func refreshNotifyMeForActiveTab(forceRender: Bool = false) {
        guard !isPrivate, engine.isRealChromium else { return }
        let url = activeTab?.currentURL
        if let notifyMePage, notifyMePage.tabID != activeTab?.tabID || notifyMePage.url != url {
            closeNotifyMe(restoreFocus: false)
        }
        guard forceRender || notifyMeBannerURL != url else { return }
        if notifyMeBannerURL != url { isNotifyMeBannerDismissed = false }
        notifyMeBannerURL = url
        displayedNotifyMeTask = NotifyMeService.shared.task(for: url)
        if displayedNotifyMeTask == nil { isNotifyMeBannerDismissed = false }
        renderNotifyMeBanner()
    }

    private func renderNotifyMeBanner() {
        notifyMeBanner.subviews.forEach { $0.removeFromSuperview() }
        notifyMeBannerHost = nil
        if let task = displayedNotifyMeTask {
            let needsApproval = task.aiDestination.map { $0 != NotifyMeAIDestination.configured.destination } ?? false
            let alertError = needsApproval ? NotifyMePage.providerChanged.localizedDescription : NotifyMeService.shared.permissionError
            let host = NSHostingView(rootView: NotifyMeBanner(
                task: task, error: alertError,
                onDismiss: { [weak self] in
                    self?.isNotifyMeBannerDismissed = true
                    self?.updateSetupBannerLayout()
                },
                onEdit: { [weak self] in self?.showNotifyMe(expectedID: task.id) }
            ))
            applyNotifyMeBannerTheme(chromeController.currentTheme, to: host)
            notifyMeBannerHost = host
            host.sizingOptions = []
            host.translatesAutoresizingMaskIntoConstraints = false
            notifyMeBanner.addSubview(host)
            NSLayoutConstraint.activate([
                host.leadingAnchor.constraint(equalTo: notifyMeBanner.leadingAnchor),
                host.trailingAnchor.constraint(equalTo: notifyMeBanner.trailingAnchor),
                host.topAnchor.constraint(equalTo: notifyMeBanner.topAnchor),
                host.bottomAnchor.constraint(equalTo: notifyMeBanner.bottomAnchor)
            ])
        }
        updateSetupBannerLayout()
    }

    private func applyNotifyMeBannerTheme(_ theme: AdaptiveChromeTheme, to host: NSHostingView<NotifyMeBanner>) {
        var view = host.rootView
        guard view.toolbarColor != theme.sampledColor || view.toolbarIsDark != theme.prefersLightInk else { return }
        view.toolbarColor = theme.sampledColor
        view.toolbarIsDark = theme.prefersLightInk
        host.rootView = view
    }

    private func tryDescribedExtension() {
        guard let preview = pendingDescribedExtension, !describedExtensionInstallInProgress else { return }
        describedExtensionInstallInProgress = true
        describedExtensionInstallError = nil
        renderDescribedExtensionBanner()

        Task { @MainActor in
            defer {
                describedExtensionInstallInProgress = false
                renderDescribedExtensionBanner()
            }
            do {
                let extensionID = try await DescribedExtensionInstallation.install(
                    preview.draft, replacing: preview.installedID, in: engine
                )
                pendingDescribedExtension = nil
                refreshExtensionsForActiveTab()
                if let anchor = extensionsCoordinator.anchorButton(forExtensionID: extensionID),
                   let item = engine.installedExtensions(for: activeTab).first(where: { $0.id == extensionID && $0.enabled }) {
                    extensionsCoordinator.onClickExtension?(item, anchor)
                }
            } catch {
                describedExtensionInstallError = error.localizedDescription
            }
        }
    }

    func promptLoadUnpackedExtension() {
        let panel = NSOpenPanel()
        panel.title = "Load Unpacked MV3 Extension"
        panel.message = "Select an unpacked Chrome extension folder containing manifest.json."
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.allowsMultipleSelection = false
        guard let win = window else { return }
        panel.beginSheetModal(for: win) { [weak self] response in
            guard let self, response == .OK, let dirURL = panel.url else { return }
            _ = self.engine.loadUnpackedExtension(atPath: dirURL.path)
            self.refreshExtensionsForActiveTab()
        }
    }

    func promptInstallCRXExtension() {
        let panel = NSOpenPanel()
        panel.title = "Install Chrome Extension (.crx / .zip)"
        panel.message = "Select a Chrome extension .crx or .zip package to install into \(BrowserSettings.shared.effectiveAppDisplayName)."
        panel.canChooseDirectories = false
        panel.canChooseFiles = true
        panel.allowsMultipleSelection = false
        guard let win = window else { return }
        panel.beginSheetModal(for: win) { [weak self] response in
            guard let self, response == .OK, let fileURL = panel.url else { return }
            self.engine.installExtensionFromCRX(atPath: fileURL.path) { [weak self] success, errorMessage in
                guard let self else { return }
                self.refreshExtensionsForActiveTab()
                if !success, let win = self.window {
                    let alert = NSAlert()
                    alert.alertStyle = .warning
                    alert.messageText = "Could Not Install Extension"
                    alert.informativeText = errorMessage ?? "The selected archive could not be unpacked or is missing manifest.json."
                    alert.addButton(withTitle: "OK")
                    alert.beginSheetModal(for: win)
                }
            }
        }
    }

    func removeExtension(withID extensionID: String) {
        extensionPopoverController.close()
        _ = engine.uninstallExtension(withID: extensionID)
        refreshExtensionsForActiveTab(animated: false)
    }

    private var pendingWindowAppearance: NSAppearance?
    private var windowAppearanceSyncWork: DispatchWorkItem?

    private func cancelWindowAppearanceSync() {
        windowAppearanceSyncWork?.cancel()
        windowAppearanceSyncWork = nil
        pendingWindowAppearance = nil
    }

    /// Applies the window appearance once colour changes have stopped for a moment and nothing is scrolling, pinching
    /// or rubber-banding, so its window-wide relayout never lands inside a gesture or a run of band crossings.
    private func scheduleWindowAppearanceSync(_ appearance: NSAppearance?, delay: TimeInterval = 0.35) {
        guard let win = window else { return }
        if win.appearance?.name == appearance?.name {
            cancelWindowAppearanceSync()
            return
        }
        pendingWindowAppearance = appearance
        windowAppearanceSyncWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, let win = self.window else { return }
            self.windowAppearanceSyncWork = nil
            if self.isTrackpadScrollActive || self.elasticScrollEngine.isElasticInteractionActive || self.nativePullToRefreshController.isActive || self.pinchCoordinator.isActive || (self.activeTab?.currentOvershootScale ?? 1) < 1 {
                self.scheduleWindowAppearanceSync(self.pendingWindowAppearance, delay: 0.25)
                return
            }
            let target = self.pendingWindowAppearance
            self.pendingWindowAppearance = nil
            if win.appearance?.name != target?.name {
                win.appearance = target
            }
            win.backgroundColor = self.chromeController.currentTheme.sampledColor
        }
        windowAppearanceSyncWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
    }

    private func applyAdaptiveTheme(_ theme: AdaptiveChromeTheme, animated: Bool) {
        let debugStart = ScrollDebugLog.isEnabled ? CACurrentMediaTime() : 0
        if ScrollDebugLog.isEnabled {
            DispatchQueue.main.async {
                ScrollDebugLog.write(String(format: "color %.4f theme main thread free again", CACurrentMediaTime()))
            }
        }
        defer {
            if ScrollDebugLog.isEnabled {
                ScrollDebugLog.write(String(format: "color %.4f theme lightInk=%d scrolling=%d took=%.1fms", debugStart,
                    theme.prefersLightInk ? 1 : 0, (self.isTrackpadScrollActive || self.elasticScrollEngine.isElasticInteractionActive) ? 1 : 0, (CACurrentMediaTime() - debugStart) * 1000))
            }
        }
        // The theme applies at once, during scroll, momentum, pinch and rubber-band too: the page under the toolbar
        // changes colour mid-gesture and the controls must follow it on the same frame. The flip is kept cheap enough
        // for that (control stacks keep a fixed appearance, so nothing re-measures); only the window-wide appearance
        // waits for an idle moment (scheduleWindowAppearanceSync).
        let isWebpage = (activeTab?.isNativeInternalPage == false) && tabLoadErrors[activeTab?.tabID ?? ""] == nil
        let effectiveTheme = theme

        // Sync NSWindow appearance so macOS 27 Tahoe renders authentic dark/light Liquid Glass
        // traffic lights (including unfocused glass rims) matching the live toolbar theme. On a web page's animated
        // colour change it waits for an idle moment: the window-wide appearance change walks every view in the
        // window, while the toolbar controls swap immutable light/dark glass surfaces on the GPU immediately.
        if isWebpage && (animated || pinchCoordinator.isActive || pinchMetricsLink != nil) {
            scheduleWindowAppearanceSync(effectiveTheme.preferredAppearance)
        } else {
            cancelWindowAppearanceSync()
            if let win = window, win.appearance?.name != effectiveTheme.preferredAppearance?.name {
                win.appearance = effectiveTheme.preferredAppearance
            }
        }

        if let host = notifyMeBannerHost {
            applyNotifyMeBannerTheme(effectiveTheme, to: host)
        }
        sidebarCapsule.apply(theme: effectiveTheme, animated: animated)
        backForwardCapsule.apply(theme: effectiveTheme, animated: animated)
        privacyShieldCapsule.apply(theme: effectiveTheme, animated: animated)
        leftCustomActionCapsule.apply(theme: effectiveTheme, animated: animated)
        extensionsCoordinator.apply(theme: effectiveTheme, animated: animated)
        rightActionCapsule.apply(theme: effectiveTheme, animated: animated)
        refreshPrivacyShieldUI()
        tabAddressBar.apply(theme: effectiveTheme, animated: animated)
        if !separateTabStripView.isHidden {
            separateTabStripView.apply(theme: effectiveTheme)
        }
        if !favoritesBarView.isHidden {
            favoritesBarView.apply(
                theme: effectiveTheme,
                isStartPage: activeTab?.isStartPage == true,
                hasFindBarBelow: isFindBarVisible
            )
        }
        if !verticalTabRailView.isHidden {
            verticalTabRailView.apply(theme: effectiveTheme)
        }
        pullToRefreshView.apply(theme: effectiveTheme)
        if tabOverviewView.isPresented {
            tabOverviewView.apply(theme: effectiveTheme)
        }
        if addressBarPopover.isShown {
            addressBarPopover.applyTheme(isDark: effectiveTheme.prefersLightInk)
        }
        if pageMenuPopover.isShown {
            pageMenuPopover.applyTheme(isDark: effectiveTheme.prefersLightInk)
        }
        if !findBarView.isHidden {
            findBarView.apply(isDark: effectiveTheme.prefersLightInk)
        }
        if customizeToolbarSheet.isPresented {
            let installed = visibleExtensionsForWindow(engine.installedExtensions(for: activeTab))
            let hiddenIDs = Set(installed.map(\.id).filter { extensionsCoordinator.isHiddenFromToolbar($0) })
            customizeToolbarSheet.refreshState(
                extensions: installed,
                hiddenExtensionIDs: hiddenIDs,
                isDark: effectiveTheme.prefersLightInk
            )
        }

        let activeFixedHeader: NSColor? = (isWebpage && activeTab != nil)
            ? resolvedFixedHeaderColor(for: activeTab!)
            : nil
        let edgeFixedHeader = isWebpage
            ? effectiveEdgeFixedHeaderColor(for: activeTab, resolvedFixed: activeFixedHeader)
            : nil
        let startVeilColor: NSColor? = (activeTab?.isStartPage == true)
            ? startPageView.effectiveTopColor
            : ((activeTab?.isHistoryPage == true)
                ? historyPageView.effectiveTopColor
                : ((activeTab?.isInspectPage == true) ? inspectPageView.effectiveTopColor : nil))
        toolbarFrostView.apply(
            prefersLightInk: effectiveTheme.prefersLightInk,
            sampledColor: activeFixedHeader ?? theme.sampledColor,
            customVeilColor: startVeilColor,
            isStartPage: activeTab?.isStartPage == true,
            fixedHeaderColor: edgeFixedHeader,
            animated: animated
        )
        if !sidebarView.isHidden {
            sidebarView.apply(theme: effectiveTheme, animated: animated)
        }
        let disableToolbarHDR = BrowserSettings.shared.isToolbarGlassHDRDisabled
        toolbarSDRClampOverlay.isClampActive = disableToolbarHDR
        verticalRailSDRClampOverlay.isClampActive = disableToolbarHDR && !verticalTabRailView.isHidden
        if disableToolbarHDR || lastAppliedToolbarHDRDisabled != disableToolbarHDR {
            lastAppliedToolbarHDRDisabled = disableToolbarHDR
            HDRColorFactory.applyToolbarGlassHDRPolicy(disabled: disableToolbarHDR, recursivelyTo: toolbarBarView.layer)
            if !verticalTabRailView.isHidden {
                HDRColorFactory.applyToolbarGlassHDRPolicy(disabled: disableToolbarHDR, recursivelyTo: verticalTabRailView.layer)
            }
        }
        webViewportScrollerView.setSurfaceDark(isWebpage ? theme.prefersLightInk : effectiveTheme.prefersLightInk)

        let pageBackdropColor = isWebpage
            ? (activeTab?.pageBackgroundColor ?? defaultWebPrepaintCanvasColor)
            : effectiveTheme.sampledColor

        CATransaction.begin()
        CATransaction.setAnimationDuration(animated ? SafariMetrics.topEdgeTintAnimationDuration : 0.0)
        mainPaneView.layer?.backgroundColor = pageBackdropColor.cgColor
        extensionBackdropFill.layer?.backgroundColor = pageBackdropColor.cgColor
        toolbarBottomHairline.layer?.backgroundColor = effectiveTheme.toolbarBottomHairlineColor.cgColor
        CATransaction.commit()

        if !(isWebpage && animated) {
            window?.backgroundColor = effectiveTheme.sampledColor
        }
    }

    // MARK: - NSWindowDelegate

    /// Enforce the declared minimum window size. AppKit derives the window's minimum from Auto Layout once the toolbar
    /// no longer forces a wide fitting size, which would otherwise let the window shrink far below `SafariMetrics`.
    func windowWillResize(_ sender: NSWindow, to frameSize: NSSize) -> NSSize {
        NSSize(width: max(frameSize.width, SafariMetrics.minWindowWidth),
               height: max(frameSize.height, SafariMetrics.minWindowHeight))
    }

    func windowDidResize(_ notification: Notification) {
        if isFullScreenTransitionInFlight {
            htmlFullscreenResizeCountDuringTransition += 1
        }
        if isHTMLFullscreenLayerAnimating {
            // During pure-GPU fullscreen enter/exit, only keep the active tab synced — never thrash background tabs.
            if let tab = activeTab {
                tab.contentView.frame = webContentHost.contentFrame
            }
            return
        }
        for tab in tabs {
            tab.contentView.frame = webContentHost.contentFrame
        }
        if let tab = activeTab {
            syncElasticMetrics(for: tab)
        }
        addressBarPopover.repositionIfShown()
        if window?.inLiveResize == false {
            persistWindowFrameIfEligible()
        }
        if tabOverviewView.isPresented {
            let liveSize = webContentHost.contentFrame.size
            for tab in tabs where !tab.isNativeInternalPage && tabLoadErrors[tab.tabID] == nil {
                tabOverviewView.updateLiveLayerSize(liveSize, forTabID: tab.tabID)
            }
            scheduleOverviewRecaptureAfterResize()
        }
    }

    /// Re-syncs native Start/History/Error cards and any non-live cards after window resize settles
    /// (live web cards already reflow at 120 Hz via `CALayerHost`).
    private var overviewResizeRecapture: DispatchWorkItem?
    private func scheduleOverviewRecaptureAfterResize() {
        overviewResizeRecapture?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, self.tabOverviewView.isPresented, !self.tabOverviewView.isTransitioning else { return }
            self.refreshOverviewNativePagesAndMirrors()
        }
        overviewResizeRecapture = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.16, execute: work)
    }

    func windowDidEndLiveResize(_ notification: Notification) {
        persistWindowFrameIfEligible()
        webContentHost.syncAllWarmChildFrames()
    }

    func windowDidMove(_ notification: Notification) {
        persistWindowFrameIfEligible()
    }

    private static let fsDebugEnabled: Bool = {
        ProcessInfo.processInfo.environment["SAFARIUM_FS_DEBUG"] == "1"
    }()

    private var fsProbeLink: CADisplayLink?
    private var fsProbeStart: CFTimeInterval = 0
    private var fsProbeLast: CFTimeInterval = 0
    private var fsProbeGaps: [String] = []
    private var fsProbeLabel = ""

    /// SAFARIUM_FS_DEBUG: logs main-thread frame gaps (>20 ms) for 0.9 s of a fullscreen transition.
    private func fsProbeFrames(_ label: String) {
        guard Self.fsDebugEnabled else { return }
        fsProbeLink?.invalidate()
        fsProbeLabel = label
        fsProbeStart = CACurrentMediaTime()
        fsProbeLast = fsProbeStart
        fsProbeGaps = []
        let link = rootView.displayLink(target: self, selector: #selector(handleFSProbe(_:)))
        link.preferFullRefreshRate()
        link.add(to: .main, forMode: .common)
        fsProbeLink = link
    }

    @objc private func handleFSProbe(_ link: CADisplayLink) {
        let now = CACurrentMediaTime()
        if now - fsProbeLast > 0.02 { fsProbeGaps.append(String(format: "%.0f@%.0f", (now - fsProbeLast) * 1000, (fsProbeLast - fsProbeStart) * 1000)) }
        fsProbeLast = now
        if now - fsProbeStart > 0.9 {
            fsDebugLog("probe \(fsProbeLabel) gaps(ms@ms)=\(fsProbeGaps.joined(separator: " "))")
            link.invalidate()
            fsProbeLink = nil
        }
    }

    private func fsDebugLog(_ message: String) {
        guard Self.fsDebugEnabled else { return }
        fputs("[SafariumFS] \(String(format: "%.3f", CACurrentMediaTime())) \(message)\n", stderr)
        fflush(stderr)
    }

    /// Computes a pure-GPU `CATransform3D` mapping `mainPaneView` (sized to `containerFrame`) onto `subFrame`
    /// in screen coordinates, accounting for any `CALayer.anchorPoint`.
    private func fullscreenLayerTransform(from containerFrame: NSRect, to subFrame: NSRect, anchorPoint: CGPoint) -> (transform: CATransform3D, scaleX: CGFloat) {
        let cw = max(1.0, containerFrame.width)
        let ch = max(1.0, containerFrame.height)
        let sx = max(0.05, subFrame.width / cw)
        let sy = max(0.05, subFrame.height / ch)
        let localX = subFrame.minX - containerFrame.minX
        let localY = subFrame.minY - containerFrame.minY
        let px = anchorPoint.x * cw
        let py = anchorPoint.y * ch
        let tx = localX - px * (1.0 - sx)
        let ty = localY - py * (1.0 - sy)
        var t = CATransform3DIdentity
        t = CATransform3DTranslate(t, tx, ty, 0.0)
        t = CATransform3DScale(t, sx, sy, 1.0)
        return (t, sx)
    }

    /// Full-screen frames AppKit actually used, per screen: on notched displays it differs by a point from what the
    /// screen metrics give, and Chromium sized 1 pt off had to resize (stale frame) at the end of the transition.
    private static var observedFullScreenFrames: [String: NSRect] = [:]
    private static func screenKey(_ screen: NSScreen) -> String {
        "\((screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber)?.intValue ?? 0):\(NSStringFromRect(screen.frame))"
    }

    private func exactFullScreenTargetFrame(for screen: NSScreen) -> NSRect {
        if let observed = Self.observedFullScreenFrames[Self.screenKey(screen)] { return observed }
        let targetW = proposedFullScreenContentSize?.width ?? screen.frame.width
        let targetH: CGFloat
        if let proposedH = proposedFullScreenContentSize?.height, proposedH > 1.0 {
            targetH = proposedH
        } else if screen.safeAreaInsets.top > 0 {
            // On notch MacBook displays, macOS pins fullscreen content right below the notch (`visibleFrame.maxY`).
            let belowNotchH = screen.visibleFrame.maxY - screen.frame.minY
            targetH = belowNotchH > 200 ? belowNotchH : max(1.0, screen.frame.height - screen.safeAreaInsets.top)
        } else {
            targetH = screen.frame.height
        }
        return NSRect(x: screen.frame.minX, y: screen.frame.minY, width: targetW, height: targetH)
    }

    private func clampedWindowedExitFrame(for window: NSWindow) -> NSRect {
        let screenVisible = (window.screen ?? NSScreen.main)?.visibleFrame ?? NSRect(x: 80, y: 80, width: 1280, height: 800)
        var targetFrame = savedWindowedFrameBeforeHTMLFullscreen ?? NSRect(
            x: screenVisible.midX - min(SafariMetrics.defaultWindowWidth, screenVisible.width) / 2.0,
            y: screenVisible.midY - min(SafariMetrics.defaultWindowHeight, screenVisible.height - 60) / 2.0,
            width: min(SafariMetrics.defaultWindowWidth, screenVisible.width),
            height: min(SafariMetrics.defaultWindowHeight, screenVisible.height - 60)
        )
        targetFrame.size.width = max(SafariMetrics.minWindowWidth, min(targetFrame.size.width, screenVisible.width))
        targetFrame.size.height = max(SafariMetrics.minWindowHeight, min(targetFrame.size.height, screenVisible.height))
        targetFrame.origin.x = max(screenVisible.minX, min(targetFrame.origin.x, screenVisible.maxX - targetFrame.size.width))
        targetFrame.origin.y = max(screenVisible.minY, min(targetFrame.origin.y, screenVisible.maxY - targetFrame.size.height))
        return targetFrame
    }

    /// True while the live-mirror fullscreen transition (enter or exit) is animating or waiting to hand over.
    private var isHTMLFullscreenZoomInFlight: Bool {
        isHTMLFullscreenLayerAnimating && htmlFullscreenTransitionBackdropLayer != nil
    }

    private func cleanupHTMLFullscreenTransitionLayers(window: NSWindow?) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        htmlFullscreenTransitionBackdropLayer?.removeAllAnimations()
        htmlFullscreenTransitionBackdropLayer?.removeFromSuperlayer()
        htmlFullscreenTransitionBackdropLayer = nil
        htmlFullscreenOverlayLayer?.removeAllAnimations()
        htmlFullscreenOverlayLayer?.removeFromSuperlayer()
        htmlFullscreenOverlayLayer = nil
        htmlFullscreenSwapTimer?.invalidate()
        htmlFullscreenSwapTimer = nil
        htmlFullscreenPendingExitShrink = nil
        if let paneLayer = mainPaneView.layer, !CATransform3DIsIdentity(paneLayer.transform) {
            paneLayer.transform = CATransform3DIdentity
            paneLayer.cornerRadius = 0.0
        }
        if mainPaneView.alphaValue < 1 { mainPaneView.alphaValue = 1 }
        isHTMLFullscreenLayerAnimating = false
        webContentHost.pinnedContentRect = nil
        if let win = window {
            (win as? SafariWindow)?.allowUnconstrainedFullScreenFrame = false
            win.isOpaque = true
            win.hasShadow = true
            if isHTMLFullscreenActive {
                win.backgroundColor = .black
            }
        }
        CATransaction.commit()
    }

    func window(_ window: NSWindow, willUseFullScreenContentSize proposedSize: NSSize) -> NSSize {
        proposedFullScreenContentSize = proposedSize
        return proposedSize
    }

    func window(_ window: NSWindow, willUseFullScreenPresentationOptions proposedOptions: NSApplication.PresentationOptions) -> NSApplication.PresentationOptions {
        if isHTMLFullscreenActive || useCustomHTMLFullscreenAnimation {
            return proposedOptions.union([.fullScreen, .autoHideMenuBar, .autoHideDock, .autoHideToolbar])
                .subtracting([.hideDock, .hideMenuBar])
        }
        return proposedOptions
    }

    func customWindowsToEnterFullScreen(for window: NSWindow, on screen: NSScreen) -> [NSWindow]? {
        guard useCustomHTMLFullscreenAnimation, htmlFullscreenOverlayLayer != nil else { return nil }
        fsDebugLog("customWindowsToEnterFullScreen frame=\(NSStringFromRect(window.frame)) screen=\(NSStringFromRect(screen.frame))")
        return [window]
    }

    func customWindowsToExitFullScreen(for window: NSWindow) -> [NSWindow]? {
        guard useCustomHTMLFullscreenAnimation, htmlFullscreenOverlayLayer != nil else { return nil }
        fsDebugLog("customWindowsToExitFullScreen frame=\(NSStringFromRect(window.frame))")
        return [window]
    }

    /// The HTML fullscreen transition never resizes Chromium while anything moves. Every resize shows stale frames
    /// for 100-400 ms (the old size anchored top-left, white around it) at moments the browser can't observe, and
    /// a zoom across them showed crops, white edges and shifts. So, before the window toggles: cover the page in
    /// black, resize Chromium to the size it will have at the end (pinned, extending past the window if needed),
    /// wait until that frame is on screen, then show a live mirror of it fitted to the current page area. The
    /// transition only moves/scales the mirror, and at the end the pane shows exactly the same picture.
    private func toggleHTMLFullscreenWindow(_ win: NSWindow, entering: Bool) {
        let token = htmlFullscreenAnimationToken
        let screen = win.screen ?? NSScreen.main
        // Entering: give the page a couple of frames to lay its fullscreen element out in the window first.
        DispatchQueue.main.asyncAfter(deadline: .now() + (entering ? 0.06 : 0)) { [weak self, weak win] in
            guard let self, let win, let screen, self.htmlFullscreenAnimationToken == token,
                  !self.isFullScreenTransitionInFlight, win.styleMask.contains(.fullScreen) != entering else { return }
            let finalWindowFrame = entering ? self.exactFullScreenTargetFrame(for: screen) : self.clampedWindowedExitFrame(for: win)
            self.htmlFullscreenExitTargetFrame = entering ? nil : finalWindowFrame
            self.prepareHTMLFullscreenContent(window: win, finalSize: finalWindowFrame.size, token: token) { [weak self, weak win] ready in
                guard let self, let win, self.htmlFullscreenAnimationToken == token,
                      win.styleMask.contains(.fullScreen) != entering else { return }
                self.fsDebugLog("toggle entering=\(entering) prepared=\(ready)")
                if !ready { self.cleanupHTMLFullscreenTransitionLayers(window: win) }
                self.useCustomHTMLFullscreenAnimation = true
                win.toggleFullScreen(nil)
            }
        }
    }

    private func prepareHTMLFullscreenContent(window: NSWindow, finalSize: NSSize, token: UInt64, completion: @escaping (Bool) -> Void) {
        guard let tab = activeTab, !tab.isNativeInternalPage else { completion(false); return }
        let started = CACurrentMediaTime()
        isHTMLFullscreenLayerAnimating = true
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        installHTMLFullscreenBackdrop(opacity: 1)
        CATransaction.commit()
        CATransaction.flush()  // black is on screen before Chromium starts resizing

        let host = webContentHost.bounds
        webContentHost.pinnedContentRect = NSRect(x: (host.midX - finalSize.width / 2).rounded(),
                                                  y: (host.midY - finalSize.height / 2).rounded(),
                                                  width: finalSize.width, height: finalSize.height)
        for t in tabs { t.contentView.frame = webContentHost.contentFrame }
        let baselineViewport = tab.viewportHeight
        var matchedAt: CFTimeInterval?
        var relaidOutAt: CFTimeInterval?
        htmlFullscreenSwapTimer?.invalidate()
        let timer = Timer(timeInterval: 1.0 / 240.0, repeats: true) { [weak self, weak window] t in
            guard let self, let window, self.htmlFullscreenAnimationToken == token else { t.invalidate(); return }
            let now = CACurrentMediaTime()
            let shown = self.activeTab?.displayedContentFrameSize ?? .zero
            if matchedAt == nil, abs(shown.width - finalSize.width) < 2, abs(shown.height - finalSize.height) < 2 { matchedAt = now }
            if relaidOutAt == nil, abs((self.activeTab?.viewportHeight ?? 0) - baselineViewport) > 2 { relaidOutAt = now }
            // The renderer reports its new viewport from the second animation frame after the resize, i.e. once a
            // frame at the new size exists; it reaches the screen a frame or two later. A busy page (still loading)
            // can take far longer than any fixed wait, and a mirror shown earlier displays the old frame.
            let ready = matchedAt != nil && (relaidOutAt.map { now - $0 > 0.05 } ?? false)
            guard ready || now - started > 1.6 else { return }
            t.invalidate()
            self.htmlFullscreenSwapTimer = nil
            self.fsDebugLog("prepared \(Int(finalSize.width))x\(Int(finalSize.height)) in \(Int((now - started) * 1000)) ms matched=\(matchedAt.map { Int(($0 - started) * 1000) } ?? -1) relaid=\(relaidOutAt.map { Int(($0 - started) * 1000) } ?? -1)")
            // The page area now: the whole window (chrome is hidden in either direction at this point).
            let pageScreen = window.convertToScreen(self.webContentHost.convert(self.webContentHost.bounds, to: nil))
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            let ok = self.installHTMLFullscreenMirror(window: window, contentSize: finalSize, fitIn: pageScreen)
            CATransaction.commit()
            completion(ok)
        }
        RunLoop.main.add(timer, forMode: .common)
        htmlFullscreenSwapTimer = timer
    }

    private func installHTMLFullscreenBackdrop(opacity: Float) {
        rootView.wantsLayer = true
        guard let rootLayer = rootView.layer else { return }
        htmlFullscreenTransitionBackdropLayer?.removeFromSuperlayer()
        let backdrop = CALayer()
        backdrop.actions = ["position": NSNull(), "bounds": NSNull(), "opacity": NSNull(), "hidden": NSNull()]
        backdrop.backgroundColor = NSColor.black.cgColor
        backdrop.frame = rootLayer.bounds
        backdrop.autoresizingMask = [.layerWidthSizable, .layerHeightSizable]
        backdrop.opacity = opacity
        backdrop.zPosition = 900
        rootLayer.addSublayer(backdrop)
        htmlFullscreenTransitionBackdropLayer = backdrop
    }

    /// Live mirror of Chromium's layer (content of `contentSize`), scaled to fit and centred in `fitIn` (screen).
    @discardableResult
    private func installHTMLFullscreenMirror(window: NSWindow, contentSize: NSSize, fitIn screenRect: NSRect) -> Bool {
        guard let rootLayer = rootView.layer, let mirror = activeTab?.makeLiveContentMirrorLayer() else { return false }
        htmlFullscreenOverlayLayer?.removeFromSuperlayer()
        mirror.actions = ["position": NSNull(), "bounds": NSNull(), "opacity": NSNull(), "transform": NSNull()]
        mirror.bounds = CGRect(origin: .zero, size: contentSize)
        mirror.zPosition = 901
        rootLayer.addSublayer(mirror)
        htmlFullscreenOverlayLayer = mirror
        placeHTMLFullscreenMirror(window: window, fitIn: screenRect)
        return true
    }

    private func placeHTMLFullscreenMirror(window: NSWindow, fitIn screenRect: NSRect) {
        guard let mirror = htmlFullscreenOverlayLayer else { return }
        let r = rootView.convert(window.convertFromScreen(screenRect), from: nil)
        let b = mirror.bounds.size
        let s = min(r.width / max(1, b.width), r.height / max(1, b.height))
        mirror.position = CGPoint(x: r.midX, y: r.midY)
        mirror.transform = CATransform3DMakeScale(s, s, 1)
    }

    /// Moves the mirror (with explicit animations) so it fits `screenRect`, and fades the backdrop.
    private func animateHTMLFullscreenMirror(window: NSWindow, to screenRect: NSRect, backdropTo: Float, duration: TimeInterval, token: UInt64, completion: @escaping () -> Void) {
        let timing = CAMediaTimingFunction(controlPoints: 0.32, 0.08, 0.24, 1.0)
        CATransaction.begin()
        CATransaction.setAnimationDuration(duration)
        CATransaction.setAnimationTimingFunction(timing)
        CATransaction.setCompletionBlock { [weak self] in
            guard let self, self.htmlFullscreenLayerAnimToken == token else { return }
            completion()
        }
        if let mirror = htmlFullscreenOverlayLayer {
            let fromPos = mirror.position, fromT = mirror.transform
            placeHTMLFullscreenMirror(window: window, fitIn: screenRect)
            let pos = CABasicAnimation(keyPath: "position")
            pos.preferFullRefreshRate()
            pos.fromValue = NSValue(point: fromPos)
            pos.toValue = NSValue(point: mirror.position)
            let tr = CABasicAnimation(keyPath: "transform")
            tr.preferFullRefreshRate()
            tr.fromValue = NSValue(caTransform3D: fromT)
            tr.toValue = NSValue(caTransform3D: mirror.transform)
            for a in [pos, tr] { a.duration = duration; a.timingFunction = timing }
            mirror.add(pos, forKey: "sxFSPosition")
            mirror.add(tr, forKey: "sxFSTransform")
        }
        if let backdrop = htmlFullscreenTransitionBackdropLayer, backdrop.opacity != backdropTo {
            let fade = CABasicAnimation(keyPath: "opacity")
            fade.preferFullRefreshRate()
            fade.fromValue = backdrop.opacity
            fade.toValue = backdropTo
            fade.duration = duration * 0.8
            fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
            backdrop.opacity = backdropTo
            backdrop.add(fade, forKey: "sxFSBackdrop")
        }
        CATransaction.commit()
        // Commit now: Chromium work right after this can hold the main thread, and an uncommitted animation then
        // started only after the Space switch had finished.
        CATransaction.flush()
    }

    /// End of a transition: the pane already shows the same picture as the mirror (same size, same place).
    private func finishHTMLFullscreenTransition(window: NSWindow?) {
        webContentHost.pinnedContentRect = nil
        for tab in tabs { tab.contentView.frame = webContentHost.contentFrame }
        cleanupHTMLFullscreenTransitionLayers(window: window)
        fsDebugLog("transition done frame=\(NSStringFromRect(window?.frame ?? .zero)) resizes=\(htmlFullscreenResizeCountDuringTransition)")
    }

    func window(_ window: NSWindow, startCustomAnimationToEnterFullScreenOn screen: NSScreen, withDuration duration: TimeInterval) {
        let targetFrame = exactFullScreenTargetFrame(for: screen)
        let mirrorScreen = htmlFullscreenOverlayLayer.map { window.convertToScreen(rootView.convert($0.frame, to: nil)) }
        htmlFullscreenResizeCountDuringTransition = 0
        isHTMLFullscreenLayerAnimating = true
        fsProbeFrames("enter")
        fsDebugLog("startCustomEnter duration=\(duration) target=\(NSStringFromRect(targetFrame))")

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        (window as? SafariWindow)?.allowUnconstrainedFullScreenFrame = true
        window.isOpaque = false
        window.hasShadow = false
        window.backgroundColor = .clear
        window.setFrame(targetFrame, display: false)
        window.contentView?.layoutSubtreeIfNeeded()
        // Chromium already has this size: pin it to the full page area (same size, no resize).
        webContentHost.pinnedContentRect = webContentHost.bounds
        for tab in tabs { tab.contentView.frame = webContentHost.contentFrame }
        htmlFullscreenTransitionBackdropLayer?.frame = rootView.layer?.bounds ?? rootView.bounds
        if let mirrorScreen { placeHTMLFullscreenMirror(window: window, fitIn: mirrorScreen) }
        CATransaction.commit()

        htmlFullscreenLayerAnimToken &+= 1
        let token = htmlFullscreenLayerAnimToken
        let fullScreen = window.convertToScreen(webContentHost.convert(webContentHost.bounds, to: nil))
        animateHTMLFullscreenMirror(window: window, to: fullScreen, backdropTo: 1, duration: duration, token: token) { [weak self, weak window] in
            self?.finishHTMLFullscreenTransition(window: window)
        }
    }

    func window(_ window: NSWindow, startCustomAnimationToExitFullScreenWithDuration duration: TimeInterval) {
        let targetFrame = htmlFullscreenExitTargetFrame ?? clampedWindowedExitFrame(for: window)
        htmlFullscreenExitTargetFrame = targetFrame
        htmlFullscreenResizeCountDuringTransition = 0
        isHTMLFullscreenLayerAnimating = true
        fsProbeFrames("exit")
        fsDebugLog("startCustomExit duration=\(duration) target=\(NSStringFromRect(targetFrame))")
        window.isOpaque = false
        window.hasShadow = false
        window.backgroundColor = .clear
        htmlFullscreenLayerAnimToken &+= 1
        let token = htmlFullscreenLayerAnimToken
        // Chromium already relaid the page out at its windowed size (before the toggle), so the main thread is free
        // and the shrink runs during the Space switch, as Safari's does.
        runHTMLFullscreenExitShrink(window: window, targetFrame: targetFrame, token: token, duration: duration)
    }

    private func runHTMLFullscreenExitShrink(window: NSWindow, targetFrame: NSRect, token: UInt64, duration: TimeInterval) {
        // The page's area in the window it returns to is the whole window (the toolbar sits over its top band).
        animateHTMLFullscreenMirror(window: window, to: targetFrame, backdropTo: 0, duration: duration, token: token) { [weak self, weak window] in
            guard let self, let window else { return }
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            if window.frame != targetFrame {
                window.setFrame(targetFrame, display: false)
            }
            self.webContentHost.pinnedContentRect = nil
            for tab in self.tabs { tab.contentView.frame = self.webContentHost.contentFrame }
            if self.restoreChromeAfterExitZoom {
                self.restoreChromeAfterExitZoom = false
                self.restoreHTMLFullscreenChrome(animated: false)
            }
            self.finishHTMLFullscreenTransition(window: window)
            CATransaction.commit()
        }
    }

    func windowWillEnterFullScreen(_ notification: Notification) {
        isFullScreenTransitionInFlight = true
        restoreChromeAfterExitZoom = false
        fsDebugLog("windowWillEnterFullScreen")
    }

    func windowDidEnterFullScreen(_ notification: Notification) {
        if let win = window, let screen = win.screen {
            Self.observedFullScreenFrames[Self.screenKey(screen)] = win.frame
        }
        isFullScreenTransitionInFlight = false
        useCustomHTMLFullscreenAnimation = false
        // A zoom still in flight finishes and cleans up itself; cutting it here snapped the last frames.
        if !isHTMLFullscreenZoomInFlight {
            htmlFullscreenLayerAnimToken &+= 1
            cleanupHTMLFullscreenTransitionLayers(window: window)
        }
        fsDebugLog("windowDidEnterFullScreen frame=\(NSStringFromRect(window?.frame ?? .zero)) resizes=\(htmlFullscreenResizeCountDuringTransition)")
        if isHTMLFullscreenActive {
            window?.toolbar?.isVisible = false
            toolbarBarView.isHidden = true
            sidebarCluster.isHidden = true
            toolbarFrostView.isHidden = true
            toolbarBottomHairline.isHidden = true
            toolbarSDRClampOverlay.isHidden = true
            verticalRailSDRClampOverlay.isHidden = true
            findBarView.isHidden = true
            updateSeparateTabStripVisibility(animated: false)
            updateVerticalTabRailVisibility(animated: false)
        }
        for tab in tabs {
            tab.contentView.frame = webContentHost.contentFrame
        }
        if pendingExitMacFullScreenAfterEnter {
            pendingExitMacFullScreenAfterEnter = false
            if let win = window, win.styleMask.contains(.fullScreen) {
                useCustomHTMLFullscreenAnimation = true
                win.toggleFullScreen(nil)
            } else if htmlFullscreenChromeRestorePending {
                restoreHTMLFullscreenChrome(animated: window?.isVisible == true)
            }
        }
    }

    func windowDidFailToEnterFullScreen(_ window: NSWindow) {
        isFullScreenTransitionInFlight = false
        useCustomHTMLFullscreenAnimation = false
        enteredMacFullScreenForHTMLVideo = false
        pendingExitMacFullScreenAfterEnter = false
        cleanupHTMLFullscreenTransitionLayers(window: window)
        fsDebugLog("windowDidFailToEnterFullScreen")
        if !isHTMLFullscreenActive || htmlFullscreenChromeRestorePending {
            restoreHTMLFullscreenChrome(animated: window.isVisible)
        }
    }

    func windowWillExitFullScreen(_ notification: Notification) {
        isFullScreenTransitionInFlight = true
        fsDebugLog("windowWillExitFullScreen isHTMLFS=\(isHTMLFullscreenActive)")
        if isHTMLFullscreenActive {
            useCustomHTMLFullscreenAnimation = true
            enteredMacFullScreenForHTMLVideo = false
            let fsTab = tabs.first(where: { $0.tabID == htmlFullscreenTabID }) ?? activeTab
            // Keep chrome hidden & backdrop black until windowDidExitFullScreen lands so YouTube never
            // flashes the windowed watch page + toolbar at fullscreen width during the exit animation.
            isHTMLFullscreenActive = false
            htmlFullscreenTabID = nil
            htmlFullscreenChromeRestorePending = true
            for t in tabs {
                syncPageTopInset(for: t)
            }
            fsTab?.exitHTMLFullscreen()
        }
    }

    func windowDidExitFullScreen(_ notification: Notification) {
        isFullScreenTransitionInFlight = false
        useCustomHTMLFullscreenAnimation = false
        fsDebugLog("didExit frame before zoom=\(NSStringFromRect(window?.frame ?? .zero))")
        if let shrink = htmlFullscreenPendingExitShrink {
            htmlFullscreenPendingExitShrink = nil
            shrink()
        }
        let zoomInFlight = isHTMLFullscreenZoomInFlight
        let landedFrame = htmlFullscreenExitTargetFrame
        htmlFullscreenExitTargetFrame = nil
        if !zoomInFlight {
            htmlFullscreenLayerAnimToken &+= 1
            if let landedFrame, let win = window, win.frame != landedFrame {
                win.setFrame(landedFrame, display: true)
            }
            cleanupHTMLFullscreenTransitionLayers(window: window)
        }
        savedWindowedFrameBeforeHTMLFullscreen = nil
        proposedFullScreenContentSize = nil
        fsDebugLog("windowDidExitFullScreen frame=\(NSStringFromRect(window?.frame ?? .zero)) resizes=\(htmlFullscreenResizeCountDuringTransition) restorePending=\(htmlFullscreenChromeRestorePending) zoomInFlight=\(zoomInFlight)")
        if zoomInFlight {
            // The exit zoom is still landing: its completion restores the chrome on the final window.
            restoreChromeAfterExitZoom = htmlFullscreenChromeRestorePending || !isHTMLFullscreenActive
        } else if htmlFullscreenChromeRestorePending || !isHTMLFullscreenActive {
            restoreHTMLFullscreenChrome(animated: window?.isVisible == true)
        }
        for tab in tabs {
            tab.contentView.frame = webContentHost.contentFrame
        }
        if pendingEnterMacFullScreenAfterExit {
            pendingEnterMacFullScreenAfterExit = false
            if isHTMLFullscreenActive, let win = window, win.isVisible, !win.styleMask.contains(.fullScreen) {
                savedWindowedFrameBeforeHTMLFullscreen = win.frame
                enteredMacFullScreenForHTMLVideo = true
                useCustomHTMLFullscreenAnimation = true
                win.toggleFullScreen(nil)
            }
        } else {
            persistWindowFrameIfEligible()
        }
    }

    func windowDidFailToExitFullScreen(_ window: NSWindow) {
        isFullScreenTransitionInFlight = false
        useCustomHTMLFullscreenAnimation = false
        htmlFullscreenExitTargetFrame = nil
        pendingEnterMacFullScreenAfterExit = false
        cleanupHTMLFullscreenTransitionLayers(window: window)
        fsDebugLog("windowDidFailToExitFullScreen")
        if htmlFullscreenChromeRestorePending || !isHTMLFullscreenActive {
            restoreHTMLFullscreenChrome(animated: window.isVisible)
        }
    }

    private func syncWindowFocusAppearance() {
        let focused = (window?.isMainWindow == true) || (window?.isKeyWindow == true)
        tabAddressBar.setWindowFocused(focused)
        separateTabStripView.setWindowFocused(focused)
    }

    func windowDidBecomeMain(_ notification: Notification) {
        syncWindowFocusAppearance()
        engine.setForegroundTab(activeTab)
    }

    func windowDidResignMain(_ notification: Notification) {
        syncWindowFocusAppearance()
        pinchCoordinator.endPhysicalGestureIfNeeded(activeTab: activeTab)
        inWindowVideoZoom.endPhysicalGestureIfNeeded()
    }

    func windowDidBecomeKey(_ notification: Notification) {
        syncWindowFocusAppearance()
        if tabs.isEmpty {
            openInitialTabsIfNeeded()
        }
        engine.setForegroundTab(activeTab)
        if !isNotifyMeBannerDismissed && displayedNotifyMeTask?.aiDestination != nil {
            renderNotifyMeBanner()
        }
        privateAutoLockTimer?.invalidate()
        privateAutoLockTimer = nil
        // Fallback for a timer that App Nap delayed: the elapsed wall-clock time still decides,
        // unless this window had a fullscreen video session active.
        if privateLockEnabled, !hasActiveFullscreenVideoSession, let resignedAt = privateResignTime,
           Date().timeIntervalSince(resignedAt) >= Self.privateAutoLockDelay {
            lockPrivateWindow(animated: true)
        }
        privateResignTime = nil
        if isPrivateWindowLocked {
            authenticateAndUnlockPrivateWindow()
        }
    }

    func windowDidResignKey(_ notification: Notification) {
        syncWindowFocusAppearance()
        pinchCoordinator.endPhysicalGestureIfNeeded(activeTab: activeTab)
        inWindowVideoZoom.endPhysicalGestureIfNeeded()
        window?.isMovable = true
        verticalTabRailView.dismissHoverPill()
        tabHoverPreviewController.dismiss(animated: false)
        schedulePrivateAutoLock()
    }

    func windowDidChangeOcclusionState(_ notification: Notification) {
        syncHTMLFullscreenTabOverlayStream()
    }

    private func handleTabHoverPreview(tabID: String, anchorView: NSView, hovered: Bool, isVertical: Bool) {
        guard hovered else {
            tabHoverPreviewController.hoverExited(tabID: tabID)
            return
        }
        guard let window,
              window.isVisible,
              window.isKeyWindow,
              !tabOverviewView.isPresented,
              !addressBarPopover.isShown,
              let tab = tabs.first(where: { $0.tabID == tabID }),
              (isVertical || tab.tabID != activeTab?.tabID) else {
            tabHoverPreviewController.dismiss(animated: false)
            return
        }

        let snap: NSImage?
        if tab.isStartPage {
            snap = cachedStartPageSnapshot ?? captureStartPageSnapshot()
        } else {
            snap = tab.cachedSnapshot ?? NavigationSnapshotStore.shared.snapshot(tabID: tab.tabID, entryID: tab.currentNavigationEntryID)?.image
        }
        if snap == nil, !tab.isNativeInternalPage, tab.currentURL?.isWebURL == true {
            // Never on screen (opened in the background): capture it now and fill the card in when it lands.
            tab.captureSnapshot(forceRefresh: true) { [weak self, weak tab] image in
                guard let self, let tab, let image else { return }
                self.tabHoverPreviewController.updateSnapshot(tabID: tab.tabID, image: image)
            }
        }

        let item = TabHoverPreviewController.PreviewItem(
            tabID: tab.tabID,
            title: tab.title,
            domain: URLInputNormalizer.displayDomain(for: tab.currentURL),
            favicon: tab.favicon,
            snapshot: snap,
            isStartPage: tab.isStartPage,
            canClose: isVertical && tabs.count > 1
        )

        let placement: TabHoverPreviewController.Placement
        if isVertical {
            let railRightInWin = verticalTabRailView.convert(NSPoint(x: verticalTabRailView.bounds.maxX, y: 0), to: nil).x
            placement = .belowVerticalPill(anchorView: anchorView, railRightXInWindow: railRightInWin)
        } else {
            placement = .below(anchorView: anchorView)
        }

        tabHoverPreviewController.hoverEntered(
            item: item,
            placement: placement,
            in: window,
            isDark: chromeController.currentTheme.prefersLightInk
        )
    }

    // MARK: - Tab Layout (`Compact` / `Separate` / `Vertical`), Auto-Close, & Private Touch ID Lock

    /// Re-syncs viewport frames, top content insets, and triggers a clean Chromium layout/compositor redraw
    /// (without reloading pages) whenever browser UI chrome changes (sidebar, tab layout, favorites bar, find bar).
    private func syncAndRedrawTabsAfterLayoutChange() {
        let frame = webContentHost.contentFrame
        let activeID = activeTab?.tabID
        for tab in tabs {
            tab.contentView.frame = frame
            // Re-synced by selectTab when it is shown again.
            if tab.tabID == tabSwitchOutgoingTabID { continue }
            syncPageTopInset(for: tab)
            if !tab.isNativeInternalPage && (tab.tabID == activeID || liveOverviewMirrorTabIDs.contains(tab.tabID)) {
                tab.requestRedrawForLayoutChange()
            }
        }
        if let tab = activeTab {
            syncElasticMetrics(for: tab, isFreshTelemetry: false)
        }
        if tabOverviewView.isPresented {
            let liveSize = frame.size
            for tab in tabs where !tab.isNativeInternalPage && tabLoadErrors[tab.tabID] == nil {
                tabOverviewView.updateLiveLayerSize(liveSize, forTabID: tab.tabID)
            }
            scheduleOverviewRecaptureAfterResize()
        }
    }

    private func applyTabLayoutPreference(animated: Bool) {
        let layout = BrowserSettings.shared.tabLayout
        tabAddressBar.singleAddressOnlyMode = (layout == "separate" || layout == "vertical")
        updateSeparateTabStripVisibility(animated: animated)
        updateVerticalTabRailVisibility(animated: animated)
        applyAdaptiveTheme(chromeController.currentTheme, animated: false)
        refreshToolbarUI(animatedTabBar: animated)
    }

    private func updateSeparateTabStripVisibility(animated: Bool) {
        updateSetupBannerLayout()
        let showSeparate = !isHTMLFullscreenActive && (BrowserSettings.shared.tabLayout == "separate") && (tabs.count > 1 || !pinnedTabIDs.isEmpty)
        let sepH: CGFloat = showSeparate ? SeparateTabStripView.barHeight : 0.0
        let showFavorites = !isHTMLFullscreenActive && BrowserSettings.shared.showFavoritesBar
        let favH: CGFloat = showFavorites ? FavoritesBarView.barHeight : 0.0
        let findH: CGFloat = isFindBarVisible ? SafariMetrics.findBannerHeight : 0.0
        let stripH = sepH + favH + (describedExtensionBannerHeight?.constant ?? 0)
        let totalExtra = stripH + findH + notifyMeRowHeight + pageProblemRowHeight

        let oldSepH = separateTabStripHeightConstraint?.constant ?? 0.0
        let oldFavH = favoritesBarHeightConstraint?.constant ?? 0.0
        let sepChanged = abs(oldSepH - sepH) > 0.5
        let favChanged = abs(oldFavH - favH) > 0.5

        if showSeparate { separateTabStripView.isHidden = false }
        favoritesBarView.isHidden = !showFavorites
        if showFavorites {
            favoritesBarView.apply(
                theme: chromeController.currentTheme,
                isStartPage: activeTab?.isStartPage == true,
                hasFindBarBelow: isFindBarVisible
            )
        }

        guard sepChanged || favChanged else {
            if !showSeparate { separateTabStripView.isHidden = true }
            return
        }

        // Favorites Bar toggles crisply (~1 frame, exact Safari `22_favbar_show.png`); Separate Tab Strip animates smoothly!
        let shouldAnimateSep = animated && sepChanged && !MotionPreference.reduced && (window?.isVisible == true)
        toolbarFrostView.topBarHeight = SafariMetrics.toolbarHeight + stripH
        tabOverviewView.toolbarTopInsetPoints = SafariMetrics.toolbarHeight + totalExtra
        startPageView.setExtraTopInset(totalExtra, animated: shouldAnimateSep)

        if shouldAnimateSep, let layer = separateTabStripView.slideContentLayer {
            separateStripAnimToken += 1
            let tok = separateStripAnimToken
            if showSeparate {
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                layer.removeAnimation(forKey: "sepStripSlide")
                layer.removeAnimation(forKey: "sepStripFade")
                separateTabStripView.isHidden = false
                separateTabStripView.alphaValue = 1.0
                separateTabStripHeightConstraint?.constant = sepH
                favoritesBarHeightConstraint?.constant = favH
                toolbarFrostHeightConstraint?.constant = ToolbarGlassView.activeTotalHeight + stripH
                tabOverviewTopConstraint?.constant = SafariMetrics.toolbarHeight + totalExtra
                webViewportScrollerTopConstraint?.constant = SafariMetrics.toolbarHeight + totalExtra
                mainPaneView.layoutSubtreeIfNeeded()
                CATransaction.commit()

                // Slide `trackView` cleanly inside clipped `separateTabStripView` so ZERO pixels ever bleed behind the toolbar.
                let startT = CATransform3DMakeTranslation(0.0, sepH, 0.0)
                let slide = CABasicAnimation(keyPath: "transform")
                slide.preferFullRefreshRate()
                slide.fromValue = NSValue(caTransform3D: startT)
                slide.toValue = NSValue(caTransform3D: CATransform3DIdentity)
                slide.duration = 0.22
                slide.timingFunction = SafariMetrics.tabReflowTimingFunction()
                let fade = CABasicAnimation(keyPath: "opacity")
                fade.preferFullRefreshRate()
                fade.fromValue = 0.0
                fade.toValue = 1.0
                fade.duration = 0.16
                fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
                CATransaction.begin()
                CATransaction.setCompletionBlock { [weak self] in
                    guard let self, self.separateStripAnimToken == tok else { return }
                    self.syncAndRedrawTabsAfterLayoutChange()
                }
                layer.transform = CATransform3DIdentity
                layer.opacity = 1.0
                layer.add(slide, forKey: "sepStripSlide")
                layer.add(fade, forKey: "sepStripFade")
                CATransaction.commit()
            } else {
                favoritesBarHeightConstraint?.constant = favH
                let endT = CATransform3DMakeTranslation(0.0, oldSepH, 0.0)
                let slide = CABasicAnimation(keyPath: "transform")
                slide.preferFullRefreshRate()
                slide.fromValue = NSValue(caTransform3D: layer.presentation()?.transform ?? CATransform3DIdentity)
                slide.toValue = NSValue(caTransform3D: endT)
                slide.duration = 0.20
                slide.timingFunction = SafariMetrics.tabReflowTimingFunction()
                let fade = CABasicAnimation(keyPath: "opacity")
                fade.preferFullRefreshRate()
                fade.fromValue = layer.presentation()?.opacity ?? 1.0
                fade.toValue = 0.0
                fade.duration = 0.16
                fade.timingFunction = CAMediaTimingFunction(name: .easeIn)
                CATransaction.begin()
                CATransaction.setCompletionBlock { [weak self] in
                    guard let self, self.separateStripAnimToken == tok else { return }
                    CATransaction.begin()
                    CATransaction.setDisableActions(true)
                    self.separateTabStripView.resetSlideTransform()
                    self.separateTabStripView.isHidden = true
                    self.separateTabStripHeightConstraint?.constant = 0.0
                    self.toolbarFrostHeightConstraint?.constant = ToolbarGlassView.activeTotalHeight + favH
                    self.tabOverviewTopConstraint?.constant = SafariMetrics.toolbarHeight + totalExtra
                    self.webViewportScrollerTopConstraint?.constant = SafariMetrics.toolbarHeight + totalExtra
                    self.mainPaneView.layoutSubtreeIfNeeded()
                    CATransaction.commit()
                    self.syncAndRedrawTabsAfterLayoutChange()
                }
                layer.transform = endT
                layer.opacity = 0.0
                layer.add(slide, forKey: "sepStripSlide")
                layer.add(fade, forKey: "sepStripFade")
                CATransaction.commit()
            }
        } else {
            separateStripAnimToken += 1
            separateTabStripView.resetSlideTransform()
            separateTabStripView.alphaValue = 1.0
            separateTabStripView.isHidden = !showSeparate
            separateTabStripHeightConstraint?.constant = sepH
            favoritesBarHeightConstraint?.constant = favH
            toolbarFrostHeightConstraint?.constant = ToolbarGlassView.activeTotalHeight + stripH
            tabOverviewTopConstraint?.constant = SafariMetrics.toolbarHeight + totalExtra
            webViewportScrollerTopConstraint?.constant = SafariMetrics.toolbarHeight + totalExtra
            mainPaneView.layoutSubtreeIfNeeded()
            syncAndRedrawTabsAfterLayoutChange()
        }
    }

    private func updateVerticalTabRailVisibility(animated: Bool) {
        // Exact macOS 27.3 Safari (`vertical_1tab_1200`, `vertical_3tabs_1200`, `29_vert_sb_open.png`):
        // - Vertical tab rail shows for 2+ tabs (or pinned tabs) in Vertical layout.
        // - Vertical tab rail DOES NOT hide when Sidebar opens; it stays visible beside the open sidebar!
        let showRail = !isHTMLFullscreenActive
            && (BrowserSettings.shared.tabLayout == "vertical")
            && (tabs.count > 1 || !pinnedTabIDs.isEmpty)
        let railW: CGFloat = showRail ? VerticalTabRailView.railWidth : 0.0
        if showRail { verticalTabRailView.isHidden = false }
        verticalRailSDRClampOverlay.isClampActive = BrowserSettings.shared.isToolbarGlassHDRDisabled && showRail
        if !showRail {
            verticalTabRailView.dismissHoverPill()
        }
        // Switch toolbarFrostView between top-only and unified L-shape (top toolbar + vertical rail as ONE glass surface).
        toolbarFrostHeightConstraint?.isActive = !showRail
        toolbarFrostBottomConstraint?.isActive = showRail
        let topStripH = chromeRowsAboveFindBar
        toolbarFrostView.topBarHeight = SafariMetrics.toolbarHeight + topStripH
        toolbarFrostView.verticalRailWidth = railW

        if abs((verticalTabRailWidthConstraint?.constant ?? 0) - railW) > 0.5 {
            let shouldAnimate = animated && !MotionPreference.reduced && (window?.isVisible == true)
            verticalRailAnimToken += 1
            let tok = verticalRailAnimToken
            if shouldAnimate, let layer = verticalTabRailView.layer {
                if showRail {
                    CATransaction.begin()
                    CATransaction.setDisableActions(true)
                    layer.removeAnimation(forKey: "vertRailSlide")
                    layer.removeAnimation(forKey: "vertRailFade")
                    verticalTabRailView.isHidden = false
                    verticalTabRailView.alphaValue = 1.0
                    verticalTabRailWidthConstraint?.constant = railW
                    mainPaneView.layoutSubtreeIfNeeded()
                    CATransaction.commit()

                    let startT = CATransform3DMakeTranslation(-railW, 0.0, 0.0)
                    let slide = CABasicAnimation(keyPath: "transform")
                    slide.preferFullRefreshRate()
                    slide.fromValue = NSValue(caTransform3D: startT)
                    slide.toValue = NSValue(caTransform3D: CATransform3DIdentity)
                    slide.duration = 0.20
                    slide.timingFunction = SafariMetrics.tabReflowTimingFunction()
                    let fade = CABasicAnimation(keyPath: "opacity")
                    fade.preferFullRefreshRate()
                    fade.fromValue = 0.0
                    fade.toValue = 1.0
                    fade.duration = 0.14
                    fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
                    CATransaction.begin()
                    CATransaction.setCompletionBlock { [weak self] in
                        guard let self, self.verticalRailAnimToken == tok else { return }
                        self.syncAndRedrawTabsAfterLayoutChange()
                    }
                    layer.transform = CATransform3DIdentity
                    layer.opacity = 1.0
                    layer.add(slide, forKey: "vertRailSlide")
                    layer.add(fade, forKey: "vertRailFade")
                    CATransaction.commit()
                } else {
                    let oldW = verticalTabRailWidthConstraint?.constant ?? VerticalTabRailView.railWidth
                    let endT = CATransform3DMakeTranslation(-oldW, 0.0, 0.0)
                    let slide = CABasicAnimation(keyPath: "transform")
                    slide.preferFullRefreshRate()
                    slide.fromValue = NSValue(caTransform3D: layer.presentation()?.transform ?? CATransform3DIdentity)
                    slide.toValue = NSValue(caTransform3D: endT)
                    slide.duration = 0.18
                    slide.timingFunction = SafariMetrics.tabReflowTimingFunction()
                    let fade = CABasicAnimation(keyPath: "opacity")
                    fade.preferFullRefreshRate()
                    fade.fromValue = layer.presentation()?.opacity ?? 1.0
                    fade.toValue = 0.0
                    fade.duration = 0.14
                    fade.timingFunction = CAMediaTimingFunction(name: .easeIn)
                    CATransaction.begin()
                    CATransaction.setCompletionBlock { [weak self] in
                        guard let self, self.verticalRailAnimToken == tok else { return }
                        CATransaction.begin()
                        CATransaction.setDisableActions(true)
                        self.verticalTabRailView.layer?.removeAnimation(forKey: "vertRailSlide")
                        self.verticalTabRailView.layer?.removeAnimation(forKey: "vertRailFade")
                        self.verticalTabRailView.layer?.transform = CATransform3DIdentity
                        self.verticalTabRailView.layer?.opacity = 1.0
                        self.verticalTabRailView.isHidden = true
                        self.verticalTabRailWidthConstraint?.constant = 0.0
                        self.mainPaneView.layoutSubtreeIfNeeded()
                        CATransaction.commit()
                        self.syncAndRedrawTabsAfterLayoutChange()
                    }
                    layer.transform = endT
                    layer.opacity = 0.0
                    layer.add(slide, forKey: "vertRailSlide")
                    layer.add(fade, forKey: "vertRailFade")
                    CATransaction.commit()
                }
            } else {
                verticalTabRailView.layer?.removeAnimation(forKey: "vertRailSlide")
                verticalTabRailView.layer?.removeAnimation(forKey: "vertRailFade")
                verticalTabRailView.layer?.transform = CATransform3DIdentity
                verticalTabRailView.layer?.opacity = 1.0
                verticalTabRailView.alphaValue = 1.0
                verticalTabRailView.isHidden = !showRail
                verticalTabRailWidthConstraint?.constant = railW
                mainPaneView.layoutSubtreeIfNeeded()
                syncAndRedrawTabsAfterLayoutChange()
            }
        } else if !showRail {
            verticalTabRailView.isHidden = true
        }
    }

    private func showTabGroupsMenu() {
        let menu = NSMenu(title: "Tab Groups")
        let count = max(1, tabs.count)
        let currentTitle = count == 1 ? "1 Tab" : "\(count) Tabs"
        let currentItem = NSMenuItem(title: currentTitle, action: #selector(handleTabGroupsShowCurrent), keyEquivalent: "")
        currentItem.target = self
        currentItem.state = .on
        menu.addItem(currentItem)
        menu.addItem(.separator())

        let emptyGroupItem = NSMenuItem(title: "New Empty Tab Group", action: #selector(handleNewEmptyTabGroup), keyEquivalent: "")
        emptyGroupItem.target = self
        menu.addItem(emptyGroupItem)

        let withThisTabTitle = count == 1 ? "New Tab Group with This Tab" : "New Tab Group with \(count) Tabs"
        let withTabItem = NSMenuItem(title: withThisTabTitle, action: #selector(handleNewTabGroupWithCurrentTab), keyEquivalent: "")
        withTabItem.target = self
        menu.addItem(withTabItem)

        let anchor: NSView = sidebarCapsule.button(for: "tabGroups") ?? sidebarCapsule
        let pt = NSPoint(x: 0, y: anchor.bounds.height + 6)
        menu.popUp(positioning: nil, at: pt, in: anchor)
    }

    @objc private func handleTabGroupsShowCurrent() {
        if !isSidebarOpen {
            toggleSidebar()
        }
    }

    @objc private func handleNewEmptyTabGroup() {
        _ = (NSApp.delegate as? AppDelegate)?.openNewWindow(url: nil, isPrivate: isPrivate)
    }

    @objc private func handleNewTabGroupWithCurrentTab() {
        let url = activeTab?.currentURL
        _ = (NSApp.delegate as? AppDelegate)?.openNewWindow(url: url, isPrivate: isPrivate)
    }

    private func pruneExpiredInactiveTabs() {
        guard let maxAge = BrowserSettings.shared.autoCloseTabInterval, tabs.count > 1 else { return }
        let now = Date()
        let activeID = activeTab?.tabID
        let expiredIndices = tabs.enumerated().compactMap { idx, tab -> Int? in
            guard tab.tabID != activeID else { return nil }
            let lastSeen = tabLastActiveAt[tab.tabID] ?? now
            return now.timeIntervalSince(lastSeen) >= maxAge ? idx : nil
        }
        for idx in expiredIndices.reversed() where tabs.count > 1 {
            closeTab(at: idx)
        }
    }

    // MARK: - Private Browsing lock

    private var privateLockEnabled: Bool { isPrivate && BrowserSettings.shared.requireTouchIDForPrivate }

    /// True while a video/element from this window is in HTML fullscreen (in-window or dedicated Space).
    var hasActiveFullscreenVideoSession: Bool {
        isHTMLFullscreenActive || htmlFullscreenLaunchPending || (htmlVideoFullscreenController?.isCurrentlyFullScreenOrTransitioning ?? false)
    }

    /// How long a Private window may sit unused (not key) before it locks. `SAFARIUM_PRIVATE_LOCK_DELAY` overrides for tests.
    static var privateAutoLockDelay: TimeInterval {
        if let raw = ProcessInfo.processInfo.environment["SAFARIUM_PRIVATE_LOCK_DELAY"],
           let value = TimeInterval(raw), value >= 1 {
            return value
        }
        return 300.0
    }

    /// Arms the away timer when the window stops being key, so the lock lands while the user is gone
    /// instead of the moment they come back. Never locks while a video from this window is in fullscreen.
    private func schedulePrivateAutoLock() {
        privateAutoLockTimer?.invalidate()
        privateAutoLockTimer = nil
        guard privateLockEnabled, !tabs.isEmpty, !isPrivateWindowLocked else { return }
        if hasActiveFullscreenVideoSession {
            privateResignTime = nil
            return
        }
        privateResignTime = Date()
        let timer = Timer(timeInterval: Self.privateAutoLockDelay, repeats: false) { [weak self] _ in
            guard let self else { return }
            self.privateAutoLockTimer = nil
            if self.hasActiveFullscreenVideoSession {
                self.privateResignTime = nil
                return
            }
            if self.privateLockFocusIsWithinWindow {
                // Still in use through one of its own sheets, popovers, sign-in popups, or fullscreen video: restart the clock.
                self.schedulePrivateAutoLock()
                return
            }
            self.lockPrivateWindow(animated: true)
        }
        timer.tolerance = 0.5
        RunLoop.main.add(timer, forMode: .common)
        privateAutoLockTimer = timer
    }

    /// Key focus is on this window or on a window that belongs to it (sheet, child, sign-in popup, fullscreen video).
    private var privateLockFocusIsWithinWindow: Bool {
        guard NSApp.isActive, let window, let key = NSApp.keyWindow else { return false }
        if key === window { return true }
        if key.sheetParent === window || key.parent === window { return true }
        if let fsWindow = htmlVideoFullscreenController?.window, key === fsWindow { return true }
        return tabs.contains { $0.authPopupWindow === key }
    }

    private func installPrivateLockObservers() {
        guard isPrivate, privateLockObservers.isEmpty else { return }
        let workspace = NSWorkspace.shared.notificationCenter
        let distributed = DistributedNotificationCenter.default()
        let lockNow: (Notification) -> Void = { [weak self] _ in
            // Lock synchronously (no fade) so the overlay is committed before the display sleeps or the lock screen shows.
            self?.lockPrivateWindow(animated: false)
        }
        let userReturned: (Notification) -> Void = { [weak self] _ in
            self?.privateLockUserReturned()
        }
        for name in [NSWorkspace.willSleepNotification, NSWorkspace.screensDidSleepNotification,
                     NSWorkspace.sessionDidResignActiveNotification] {
            privateLockObservers.append((workspace, workspace.addObserver(forName: name, object: nil, queue: .main, using: lockNow)))
        }
        privateLockObservers.append((workspace, workspace.addObserver(
            forName: NSWorkspace.sessionDidBecomeActiveNotification, object: nil, queue: .main, using: userReturned)))
        for name in ["com.apple.screenIsLocked", "com.apple.screensaver.didstart"] {
            privateLockObservers.append((distributed, distributed.addObserver(
                forName: Notification.Name(name), object: nil, queue: .main, using: lockNow)))
        }
        for name in ["com.apple.screenIsUnlocked", "com.apple.screensaver.didstop"] {
            privateLockObservers.append((distributed, distributed.addObserver(
                forName: Notification.Name(name), object: nil, queue: .main, using: userReturned)))
        }
        // A sheet of this window becoming key means the user came back to it.
        privateLockObservers.append((NotificationCenter.default, NotificationCenter.default.addObserver(
            forName: NSWindow.didBecomeKeyNotification, object: nil, queue: .main
        ) { [weak self] note in
            guard let self, let key = note.object as? NSWindow, key !== self.window,
                  key.sheetParent === self.window else { return }
            self.privateLockUserReturned()
        }))
    }

    private func removePrivateLockObservers() {
        for entry in privateLockObservers {
            entry.center.removeObserver(entry.token)
        }
        privateLockObservers.removeAll()
        privateAutoLockTimer?.invalidate()
        privateAutoLockTimer = nil
    }

    private func privateLockUserReturned() {
        guard isPrivateWindowLocked, privateLockFocusIsWithinWindow else { return }
        authenticateAndUnlockPrivateWindow()
    }

    private func lockPrivateWindow(animated: Bool) {
        privateAutoLockTimer?.invalidate()
        privateAutoLockTimer = nil
        guard privateLockEnabled, !tabs.isEmpty, !isPrivateWindowLocked else { return }
        isPrivateWindowLocked = true
        privateLockTransitionToken &+= 1
        guard let window else { return }

        tabHoverPreviewController.dismiss(animated: false)
        // Keyboard focus must leave the page: keystrokes would otherwise still reach it under the overlay.
        let responder = window.firstResponder
        if let editor = responder as? NSTextView, editor.isFieldEditor, let owner = editor.delegate as? NSView {
            privateLockSavedResponder = owner
        } else if let view = responder as? NSView, view !== privateLockOverlay, !view.isDescendant(of: privateLockOverlay) {
            privateLockSavedResponder = view
        } else {
            privateLockSavedResponder = nil
        }
        privateLockOverlay.resetScannerState()
        privateLockOverlay.armUnlock { [weak self] in
            self?.unlockPrivateWindow(animated: true)
        }
        privateLockOverlay.isHidden = false
        window.makeFirstResponder(privateLockOverlay)
        window.isMovable = true
        hideAuxiliaryWindowsForPrivateLock()
        // VoiceOver must not walk into the page, tab titles or toolbar behind the overlay.
        rootView.setAccessibilityChildren([privateLockOverlay])
        syncWindowTitle()

        let visible = window.isVisible && window.occlusionState.contains(.visible)
        privateLockOverlay.layer?.removeAllAnimations()
        privateLockOverlay.alphaValue = 1.0
        if animated && visible && !MotionPreference.reduced, let layer = privateLockOverlay.layer {
            // Explicit from-value: an alpha set to 0 and animated to 1 in the same transaction animates from the
            // uncommitted presentation value (1) and snaps in.
            let fade = CABasicAnimation(keyPath: "opacity")
            fade.fromValue = 0.0
            fade.toValue = 1.0
            fade.duration = 0.42
            fade.timingFunction = CAMediaTimingFunction(controlPoints: 0.22, 0.61, 0.36, 1.0)
            layer.add(fade, forKey: "sxPrivateLockFade")
            privateLockOverlay.playLockedEntrance()
        } else {
            CATransaction.flush()
        }
    }

    private func unlockPrivateWindow(animated: Bool) {
        privateLockOverlay.cancelPendingAuthentication()
        guard isPrivateWindowLocked else { return }
        isPrivateWindowLocked = false
        privateResignTime = nil
        privateLockTransitionToken &+= 1
        let token = privateLockTransitionToken

        restoreAuxiliaryWindowsAfterPrivateLock()
        rootView.setAccessibilityChildren(nil)
        syncWindowTitle()
        if let window, let saved = privateLockSavedResponder as? NSView, saved.window === window {
            window.makeFirstResponder(saved)
        }
        privateLockSavedResponder = nil

        let visible = (window?.isVisible ?? false) && (window?.occlusionState.contains(.visible) ?? false)
        guard animated && visible && !MotionPreference.reduced else {
            privateLockOverlay.isHidden = true
            privateLockOverlay.alphaValue = 1.0
            return
        }
        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.28
            ctx.timingFunction = CAMediaTimingFunction(controlPoints: 0.4, 0.0, 0.2, 1.0)
            ctx.allowsImplicitAnimation = true
            privateLockOverlay.animator().alphaValue = 0
        }, completionHandler: { [weak self] in
            guard let self, self.privateLockTransitionToken == token, !self.isPrivateWindowLocked else { return }
            self.privateLockOverlay.isHidden = true
            self.privateLockOverlay.alphaValue = 1.0
        })
    }

    func refreshAppDisplayName() {
        syncWindowTitle()
        startPageView.refreshAppDisplayName()
    }

    /// The window title shows in the Window menu, Mission Control and the Dock; a locked window must not leak the page title.
    private func syncWindowTitle() {
        guard let active = activeTab else { return }
        let winTitle: String
        if isPrivateWindowLocked {
            winTitle = "Private Browsing"
        } else {
            let appName = BrowserSettings.shared.effectiveAppDisplayName
            let cleanTitle = active.title.trimmingCharacters(in: .whitespacesAndNewlines)
            let baseTitle = cleanTitle.isEmpty ? (isPrivate ? "\(appName) — Private" : appName) : cleanTitle
            winTitle = isPrivate && !baseTitle.contains("Private") ? "\(baseTitle) — Private" : baseTitle
        }
        if window?.title != winTitle {
            window?.title = winTitle
        }
    }

    private func authenticateAndUnlockPrivateWindow() {
        guard isPrivateWindowLocked else { return }
        privateLockOverlay.beginBiometricUnlock(
            reason: "unlock Private Browsing",
            onUnlocked: { [weak self] in
                self?.unlockPrivateWindow(animated: true)
            }
        )
    }

    /// Popovers, sheets, devtools and sign-in popups draw above the overlay; make them invisible and inert while locked.
    private func hideAuxiliaryWindowsForPrivateLock() {
        guard let window else { return }
        var targets: [NSWindow] = window.childWindows ?? []
        if let sheet = window.attachedSheet { targets.append(sheet) }
        for tab in tabs {
            if let popup = tab.authPopupWindow, popup.isVisible { targets.append(popup) }
        }
        for target in targets where !privateLockHiddenWindows.contains(where: { $0.window === target }) {
            privateLockHiddenWindows.append((target, target.alphaValue, target.ignoresMouseEvents))
            target.alphaValue = 0
            target.ignoresMouseEvents = true
        }
    }

    private func restoreAuxiliaryWindowsAfterPrivateLock() {
        for entry in privateLockHiddenWindows {
            entry.window.alphaValue = entry.alpha
            entry.window.ignoresMouseEvents = entry.ignoresMouse
        }
        privateLockHiddenWindows.removeAll()
    }

    /// Locked: only app/window-level shortcuts that never reveal or act on this window's tabs get through.
    private func filterKeyDownWhilePrivateLocked(_ event: NSEvent) -> NSEvent? {
        let mods = event.modifierFlags.intersection([.command, .shift, .option, .control])
        let key = event.charactersIgnoringModifiers?.lowercased() ?? ""
        let editingPassword = privateLockOverlay.isEditingPassword
        if mods.contains(.command) {
            if ["q", "h", "m", "n", "`", ","].contains(key) { return event }
            if key == "w" && mods.contains(.shift) { return event }         // Close Window
            if key == "f" && mods.contains(.control) { return event }       // Enter/Exit Full Screen
            if editingPassword && ["a", "c", "v", "x", "z"].contains(key)
                && !mods.contains(.control) && !mods.contains(.option) {
                return event
            }
            return nil
        }
        if editingPassword { return event }
        if event.keyCode == 36 || event.keyCode == 76 || event.keyCode == 49 { // Return, Enter, Space
            authenticateAndUnlockPrivateWindow()
        }
        return nil
    }

    func windowWillClose(_ notification: Notification) {
        stopPinchMetrics()
        removePrivateLockObservers()
        restoreAuxiliaryWindowsAfterPrivateLock()
        closeNotifyMe(restoreFocus: false)
        NotificationCenter.default.removeObserver(self, name: NotifyMeService.tasksDidChange, object: nil)
        memoryPressureSource?.cancel()
        memoryPressureSource = nil
        warmBackgroundTabIDs.removeAll()
        // CADisplayLink retains its target: invalidate so a close during the sidebar slide cannot leak the controller.
        sidebarDisplayLink?.invalidate()
        sidebarDisplayLink = nil
        elasticScrollEngine.resetImmediately()
        nativePullToRefreshController.resetImmediately()
        webViewportScrollerView.hideImmediately()
        swipeNavigationController.cancelImmediately()
        tabOverviewView.interruptSpringForInteractivePinch()
        autoCloseTimer?.invalidate()
        autoCloseTimer = nil
        persistCurrentSession()
        if !isPrivate {
            (NSApp.delegate as? AppDelegate)?.recordClosedWindow(tabs: tabsForClosedWindowRecord, frame: window?.frame)
        }
        dismissAddressBarPopover(animated: false)
        extensionPopoverController.close()
        verticalTabRailView.dismissHoverPill()
        tabHoverPreviewController.dismiss(animated: false)
        tabOverviewView.releaseCachedCards()
        cachedStartPageSnapshot = nil
        cachedStartPageSnapshotSize = .zero
        for id in Array(downloadHosts.keys) { releaseDownloadHost(id) }
        let toClose = tabs
        tabs.removeAll()
        for tab in toClose {
            NavigationSnapshotStore.shared.removeTab(tab.tabID)
            PrivacyReportStore.shared.removeTabStats(forTabID: tab.tabID)
            tab.closeTab()
        }
        privacyPopover.close()
        privacySummaryWorkItem?.cancel()
        privacySummaryWorkItem = nil
        (NSApp.delegate as? AppDelegate)?.windowControllerDidClose(self)
    }

    // MARK: - BrowserTabEngineDelegate

    func tabEngine(_ tab: BrowserTabEngine, didUpdateNavigationEntryIDs currentID: Int, previousID: Int, nextID: Int, validEntryIDs: [Int]) {
        if !validEntryIDs.isEmpty {
            NavigationSnapshotStore.shared.prune(tabID: tab.tabID, keepingEntryIDs: Set(validEntryIDs))
        }
        if tab === activeTab {
            NavigationSnapshotStore.shared.prewarm(tabID: tab.tabID, entryIDs: [previousID, nextID])
        }
    }

    func tabEngine(_ tab: BrowserTabEngine, didUpdateNavigationSnapshotData jpegData: Data, entryID: Int, logicalSize: CGSize, backingScale: CGFloat, backgroundColor: NSColor?) {
        NavigationSnapshotStore.shared.storeJPEG(
            jpegData,
            tabID: tab.tabID,
            entryID: entryID,
            logicalSize: logicalSize,
            backingScale: backingScale,
            backgroundColor: backgroundColor
        )
    }

    func tabEngine(_ tab: BrowserTabEngine, didBecomeVisuallyReadyForNavigation fromBFCache: Bool) {
        visuallyReadyTabIDs.insert(tab.tabID)
        guard tab === activeTab else { return }
        if !deferredHiddenTabIDs.isEmpty { scheduleDeferredTabHides(fallbackDelay: 0.05) }
        swipeNavigationController.finishTransitionRevealIfNeeded(fromBFCache: fromBFCache)
        navigationTransitionCoordinator.completeTransitionIfNeeded(tabID: tab.tabID, fromBFCache: fromBFCache)
    }

    func tabEngine(_ tab: BrowserTabEngine, didChangeURL url: URL?) {
        if !isPrivate { onSessionStateDidChange?() }
        if tab === activeTab, url != nil {
            extensionPopoverController.close()
            if isDistractionControlActive && tab.tabID == distractionSessionTabID {
                let newHost = DistractionControlStore.normalizedHost(for: url)
                if newHost != distractionSessionHost {
                    finishDistractionControl(commit: false)
                }
            }
        }
        if url?.scheme != "chrome-error" && url != tabLoadErrors[tab.tabID]?.failedURL {
            tabLoadErrors.removeValue(forKey: tab.tabID)
            reloadingErrorTabIDs.remove(tab.tabID)
        }

        refreshToolbarUI()
        if let url, url.isWebURL, let rawHost = url.host, !rawHost.isEmpty {
            let cleanHost = PrivacyDomainClassifier.sanitizeHostForStorage(rawHost)
            let protectionsEnabled = effectiveProtectionsEnabled(forHost: cleanHost)
            let inferredSecurity = resolvedSecurityState(for: tab, url: url, cleanHost: cleanHost)
            let existingSnap = PrivacyReportStore.shared.tabSnapshot(forTabID: tab.tabID)
            if existingSnap == nil || existingSnap?.host != cleanHost {
                PrivacyReportStore.shared.resetTabStats(
                    forTabID: tab.tabID,
                    host: cleanHost,
                    isPrivate: isPrivate,
                    securityState: inferredSecurity,
                    protectionsEnabled: protectionsEnabled,
                    preserveMatchingHostEvents: true
                )
            } else if let existingSnap {
                let nextSecurity: ConnectionSecurityState
                if tab.connectionSecurityState != .internalPage,
                   let rawSecHost = tab.connectionSecurityHost, !rawSecHost.isEmpty,
                   PrivacyDomainClassifier.sanitizeHostForStorage(rawSecHost) == cleanHost {
                    nextSecurity = tab.connectionSecurityState
                } else if existingSnap.securityState == .upgradedHTTPS || existingSnap.securityState == .certificateError {
                    nextSecurity = existingSnap.securityState
                } else {
                    nextSecurity = inferredSecurity
                }
                PrivacyReportStore.shared.updateConnectionSecurity(nextSecurity, host: cleanHost, forTabID: tab.tabID, isPrivate: isPrivate)
                PrivacyReportStore.shared.updateProtectionsEnabled(protectionsEnabled, forTabID: tab.tabID, isPrivate: isPrivate)
            }
            if !engine.isRealChromium {
                PrivacyReportStore.shared.recordPageVisit(host: cleanHost, tabID: tab.tabID, isPrivate: isPrivate)
            }
        } else {
            PrivacyReportStore.shared.resetTabStats(
                forTabID: tab.tabID,
                host: "",
                isPrivate: isPrivate,
                securityState: .internalPage,
                protectionsEnabled: BrowserSettings.shared.preventCrossSiteTracking
            )
        }
        if !isPrivate, let url, url.isWebURL,
           let host = url.host, !host.isEmpty {
            let domain = URLInputNormalizer.displayDomain(for: url)
            let rawTitle = tab.title.trimmingCharacters(in: .whitespacesAndNewlines)
            let cleanTitle = (rawTitle.isEmpty || rawTitle.lowercased() == "about:blank") ? domain : rawTitle
            recentSites.removeAll { $0.domain == domain }
            recentSites.insert(.init(title: cleanTitle, domain: domain, url: url, favicon: tab.favicon), at: 0)
            if recentSites.count > 6 { recentSites = Array(recentSites.prefix(6)) }
            startPageView.recordRecentVisit(title: cleanTitle, url: url, favicon: tab.favicon)
            AssetLoader.shared.recordHistoryVisit(url: url, title: cleanTitle)
            SuggestionUsageStore.shared.recordPassiveVisit(url: url, title: cleanTitle, isPrivate: false)
        }
        if tab === activeTab {
            refreshPrivacyShieldUI()
            updateStartPageVisibility()
            if tab.isNativeInternalPage {
                swipeNavigationController.finishTransitionRevealIfNeeded(fromBFCache: true)
                navigationTransitionCoordinator.completeTransitionIfNeeded(tabID: tab.tabID, fromBFCache: true)
            }
            elasticScrollEngine.setReloadableWebPage(!tab.isNativeInternalPage)
            syncElasticMetrics(for: tab)
            if !tab.isNativeInternalPage && !engine.isRealChromium {
                scheduleMockTabColorSample(delay: 0.15)
            }
        }
    }

    func tabEngine(_ tab: BrowserTabEngine, didChangeTitle title: String) {
        refreshToolbarUI()
        if tabOverviewView.isPresented {
            tabOverviewView.updateCardMetadata(title: title, url: tab.currentURL, favicon: tab.favicon, forTabID: tab.tabID)
        }
        if !isPrivate, let url = tab.currentURL, url.isWebURL,
           !title.isEmpty, title.lowercased() != "about:blank" {
            let domain = URLInputNormalizer.displayDomain(for: url)
            if let idx = recentSites.firstIndex(where: { $0.domain == domain }) {
                let prev = recentSites[idx]
                recentSites[idx] = .init(title: title, domain: domain, url: prev.url, favicon: tab.favicon ?? prev.favicon)
            }
            startPageView.recordRecentVisit(title: title, url: url, favicon: tab.favicon)
            AssetLoader.shared.updateHistoryTitle(url: url, title: title)
            SuggestionUsageStore.shared.updateStoredTitle(url: url, title: title, isPrivate: false)
        }
    }

    func tabEngine(_ tab: BrowserTabEngine, didChangeLoading isLoading: Bool, canGoBack: Bool, canGoForward: Bool) {
        // Do NOT clear `visuallyReadyTabIDs` on subframe/analytics `isLoading == true` bursts;
        // only clear on real main-frame navigation starts / reloads / failures so Hide Distracting Items
        // never disappears permanently on loaded pages with dynamic iframes.
        if !isLoading {
            syncPageTopInset(for: tab)
            applySavedDistractionRules(for: tab)
        }
        if !isLoading && !tab.isNativeInternalPage && tabLoadErrors[tab.tabID] == nil &&
            tabOverviewView.isPresented && !tabOverviewView.isTransitioning {
            let isLiveOverviewTab = (tab === activeTab) || liveOverviewMirrorTabIDs.contains(tab.tabID)
            if isLiveOverviewTab, let live = tab.makeLiveContentMirrorLayer() {
                tabOverviewView.updateLiveLayer(live, forTabID: tab.tabID)
            } else if !tabOverviewView.hasLiveLayer(forTabID: tab.tabID) {
                let tabID = tab.tabID
                let token = overviewRefreshToken
                tab.captureSnapshot(forceRefresh: true) { [weak self] image in
                    guard let self, let image,
                          self.overviewRefreshToken == token,
                          self.tabOverviewView.isPresented else { return }
                    self.tabOverviewView.updateSnapshot(image, forTabID: tabID)
                }
            }
        }
        if !isLoading && tab !== activeTab && !tab.isNativeInternalPage && tab.cachedSnapshot == nil &&
            tab.currentURL?.isWebURL == true && tabLoadErrors[tab.tabID] == nil {
            // A tab opened in the background has never been on screen, so it has no preview for tab hover or
            // Tab Overview (and nothing to cover its first reveal). Render one off screen once it settles.
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.8) { [weak self, weak tab] in
                guard let self, let tab, tab !== self.activeTab, tab.cachedSnapshot == nil, !tab.isLoading,
                      self.tabs.contains(where: { $0 === tab }) else { return }
                tab.captureSnapshot(forceRefresh: true) { _ in }
            }
        }
        refreshToolbarUI()
        if tab === activeTab {
            elasticScrollEngine.notifyPageLoadingStateChanged(isLoading: isLoading)
            nativePullToRefreshController.notifyPageLoadingStateChanged(isLoading: isLoading)
            syncElasticMetrics(for: tab)
        }
        if !isLoading && reloadingErrorTabIDs.remove(tab.tabID) != nil {
            tabLoadErrors.removeValue(forKey: tab.tabID)
            if tab === activeTab {
                updateStartPageVisibility()
            }
        }
        if tab === activeTab && !isLoading {
            // On real Chromium, `didChangeLoading(false)` can fire before main-frame commit (subframe bursts,
            // pre-commit `OnLoadingStateChange(true)` mapped while `_mainFrameLoading == false`, or BFCache before
            // the Viz rasterization barrier completes). Wait for `didBecomeVisuallyReadyForNavigation` instead so
            // swipe/transition snapshots never tear down early and flash the departing page.
            if !engine.isRealChromium || tab.isNativeInternalPage {
                swipeNavigationController.finishTransitionRevealIfNeeded()
                navigationTransitionCoordinator.completeTransitionIfNeeded(tabID: tab.tabID, fromBFCache: false)
            }
            if !tab.isStartPage && tabLoadErrors[tab.tabID] == nil {
                if let url = tab.currentURL, url.isWebURL {
                    let desiredZoom = BrowserSettings.shared.pageZoomFactor(for: url)
                    if abs(tab.pageZoomFactor - desiredZoom) > 0.01 {
                        tab.setPageZoomFactor(desiredZoom)
                    }
                    syncPageTopInset(for: tab, zoomOverride: desiredZoom)
                }
                // On real Chromium, BrowserCore's rewritten zero-jank SXTopEdgeColorSampler pushes `didSampleTopEdgeColor:`
                // automatically with zero Swift-side polling/timers. Only MockBrowserEngine needs a manual sample tick.
                if !engine.isRealChromium {
                    scheduleMockTabColorSample(delay: 0.10)
                }
            }
        }
    }

    func tabEngine(_ tab: BrowserTabEngine, didFailLoad error: BrowserPageLoadError) {
        // Chromium can reject a custom scheme before OnBeforeBrowse runs.
        if error.errorCode == -302, tab === activeTab,
           SXBrowserTab.promptForExternalURL(error.failedURL, in: window) {
            navigationTransitionCoordinator.cancelImmediately()
            swipeNavigationController.finishTransitionRevealIfNeeded()
            return
        }
        visuallyReadyTabIDs.remove(tab.tabID)
        reloadingErrorTabIDs.remove(tab.tabID)
        tabLoadErrors[tab.tabID] = error
        if tab === activeTab {
            deferredRevealWebToolbarSyncTabID = nil
            navigationTransitionCoordinator.cancelImmediately()
            updateStartPageVisibility()
            swipeNavigationController.finishTransitionRevealIfNeeded()
            refreshToolbarUI()
        }
    }

    func tabEngineDidRequestNavigateBack(_ tab: BrowserTabEngine) {
        guard tab === activeTab else { return }
        navigateBackInActiveTab()
    }

    // MARK: - Renderer crash / hang recovery (Safari: reload once with a notice, error page if it recurs)

    /// `window.close()` from a script-opened tab: drop it from the strip like Safari (the opener comes back via
    /// `nextTabIndexAfterClosing`). Without this the closed browser left a blank, still-selected tab behind.
    func tabEngineDidCloseFromPage(_ tab: BrowserTabEngine) {
        guard let index = tabs.firstIndex(where: { $0 === tab }) else { return }
        closeTab(at: index, keepOverviewOpen: isTabOverviewCurrentlyOpen)
    }

    func tabEngine(_ tab: BrowserTabEngine, renderProcessDidTerminate reason: RenderProcessTerminationReason) {
        guard tabs.contains(where: { $0 === tab }) else { return }
        let tabID = tab.tabID
        pageProblemBanner.dismiss(kind: .unresponsive, tabID: tabID)
        let userKilled = userTerminatedRendererTabIDs.remove(tabID) != nil
        let now = CACurrentMediaTime()
        if reason != .evictedForMemory, !userKilled,
           let last = lastCrashRecoveryAt[tabID], now - last < 30 {
            // Crashed again right after the automatic reload: stop and show the error page.
            lastCrashRecoveryAt.removeValue(forKey: tabID)
            renderProcessGoneTabIDs.removeValue(forKey: tabID)
            let url = tab.currentURL ?? URL(string: "about:blank")!
            tabEngine(tab, didFailLoad: BrowserPageLoadError(
                failedURL: url, errorCode: BrowserPageLoadError.repeatedRendererCrashCode, errorText: ""))
            return
        }
        let recordedReason: RenderProcessTerminationReason = userKilled ? .evictedForMemory : reason
        if tab === activeTab, !tab.isNativeInternalPage, window?.isVisible == true {
            recoverTerminatedRenderer(of: tab, reason: recordedReason)
        } else {
            renderProcessGoneTabIDs[tabID] = recordedReason
        }
    }

    func tabEngine(_ tab: BrowserTabEngine, renderProcessDidChangeResponsiveness responsive: Bool) {
        if responsive {
            pageProblemBanner.dismiss(kind: .unresponsive, tabID: tab.tabID)
        } else if tab === activeTab {
            showPageProblemBanner(.unresponsive, for: tab)
        }
    }

    /// Loads the page again in a fresh renderer. `.evictedForMemory` (Chromium discard or a user-requested
    /// reload of a hung page) reloads quietly; real crashes get Safari's notice.
    private func recoverTerminatedRenderer(of tab: BrowserTabEngine, reason: RenderProcessTerminationReason) {
        renderProcessGoneTabIDs.removeValue(forKey: tab.tabID)
        guard tabLoadErrors[tab.tabID] == nil else { return }
        if reason != .evictedForMemory {
            lastCrashRecoveryAt[tab.tabID] = CACurrentMediaTime()
            showPageProblemBanner(.reloadedAfterCrash, for: tab)
        }
        resetTabPrivacyStatsBeforeReload(for: tab)
        tab.reloadAfterRenderProcessTermination()
        if tab === activeTab { refreshPrivacyShieldUI() }
    }

    private func showPageProblemBanner(_ kind: PageProblemBannerView.Kind, for tab: BrowserTabEngine) {
        pageProblemBanner.show(kind, tabID: tab.tabID)
    }

    func tabEngineDidRequestNavigateForward(_ tab: BrowserTabEngine) {
        guard tab === activeTab else { return }
        navigateForwardInActiveTab()
    }

    func tabEngine(_ tab: BrowserTabEngine, didRecordPrivacyEvent event: PrivacyEvent) {
        let effectiveEvent: PrivacyEvent
        if isPrivate && !event.isPrivate {
            effectiveEvent = PrivacyEvent(
                id: event.id,
                eventType: event.eventType,
                pageHost: event.pageHost,
                trackerHost: event.trackerHost,
                entityDomain: event.entityDomain,
                ownerName: event.ownerName,
                category: event.category,
                detail: event.detail,
                count: event.count,
                isPrivate: true,
                timestamp: event.timestamp
            )
        } else {
            effectiveEvent = event
        }
        PrivacyReportStore.shared.record(effectiveEvent, forTabID: tab.tabID)
        if tab === activeTab {
            refreshPrivacyShieldUI()
        }
    }

    func tabEngine(_ tab: BrowserTabEngine, didUpdateConnectionSecurity state: ConnectionSecurityState, host: String) {
        let cleanHost = PrivacyDomainClassifier.sanitizeHostForStorage(host)
        let prot = effectiveProtectionsEnabled(forHost: cleanHost)
        if let existing = PrivacyReportStore.shared.tabSnapshot(forTabID: tab.tabID) {
            PrivacyReportStore.shared.updateConnectionSecurity(state, host: cleanHost, forTabID: tab.tabID, isPrivate: isPrivate)
            if existing.host != cleanHost {
                PrivacyReportStore.shared.updateProtectionsEnabled(prot, forTabID: tab.tabID, isPrivate: isPrivate)
            }
        } else {
            PrivacyReportStore.shared.resetTabStats(
                forTabID: tab.tabID,
                host: cleanHost,
                isPrivate: isPrivate,
                securityState: state,
                protectionsEnabled: prot
            )
        }
        if tab === activeTab {
            refreshPrivacyShieldUI()
        }
    }

    private func scheduleOnScreenColorResample(for tab: BrowserTabEngine) {
        // Two frames: the incoming tab has to be on screen for the sampler to read its pixels.
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) { [weak self, weak tab] in
            guard let self, let tab, self.activeTab === tab else { return }
            tab.sampleTopEdgeColor(stripHeight: SafariMetrics.topEdgeStripHeight) { [weak self, weak tab] sample in
                guard let self, let tab, let sample, self.activeTab === tab else { return }
                self.tabEngine(tab, didSampleTopEdgeColor: sample)
            }
        }
    }

    private func scheduleMockTabColorSample(delay: TimeInterval) {
        guard !engine.isRealChromium else { return }
        pendingMockColorSampleWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, let tab = self.activeTab else { return }
            tab.sampleTopEdgeColor(stripHeight: SafariMetrics.topEdgeStripHeight) { [weak self] sample in
                if let self, let sample, tab === self.activeTab {
                    self.tabEngine(tab, didSampleTopEdgeColor: sample)
                }
            }
        }
        pendingMockColorSampleWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
    }

    /// `isFreshTelemetry: false` for the pre-event sync of cached values (see `ElasticScrollEngine.updateMetrics`).
    private func syncElasticMetrics(for tab: BrowserTabEngine, isFreshTelemetry: Bool = true) {
        let hasReportedViewport = tab.viewportHeight > 1.0
        let zoom = max(0.25, CGFloat(tab.pageZoomFactor))
        let vhCSS = hasReportedViewport ? tab.viewportHeight : (webContentHost.bounds.height / zoom)
        // When native Chromium top content inset is active, Blink's `window.innerHeight` (`tab.viewportHeight`)
        // is already the unobscured viewport height (`(hostHeight - webPageTopInset) / zoom`), so avoid subtracting twice.
        let topH: CGFloat = (tab.usesNativeTopContentInset && hasReportedViewport) ? 0.0 : webPageTopInset
        elasticScrollEngine.obscuredTopInset = topH
        elasticScrollEngine.updateMetrics(
            scrollY: tab.scrollY,
            contentHeight: tab.contentHeight,
            viewportHeight: vhCSS,
            canInnerScrollUp: tab.canInnerScrollUp,
            canInnerScrollDown: tab.canInnerScrollDown,
            isReloadableWebPage: !tab.isNativeInternalPage && tab.pageScale <= 1.01,
            isPageLoading: tab.isLoading,
            pageScale: tab.pageScale,
            pageZoomFactor: zoom,
            resyncEstimate: isFreshTelemetry
        )
        if tab === activeTab {
            let eligible = !tab.isNativeInternalPage && tabLoadErrors[tab.tabID] == nil && !tabOverviewView.isPresented
            webViewportScrollerView.setPageEligible(eligible)
            webViewportScrollerView.updateMetrics(
                scrollY: tab.scrollY,
                contentHeight: tab.contentHeight,
                viewportHeight: vhCSS,
                topObscuredInset: topH,
                pageScale: tab.pageScale,
                flashIfChanged: isFreshTelemetry
            )
        }
    }

    /// How far page content has moved under the toolbar: the page's scroll offset plus any rubber-band shift
    /// that pushes the web view up (bottom overscroll, or a page shorter than the window). Without the
    /// rubber-band part, a bouncing page slid under the toolbar while the edge still thought it was at the top.
    /// Height of everything above the page (toolbar + separate tab strip). The web view runs behind it and the
    /// page gets this as its top inset (`__sxSetTopInset`, BrowserCore `installUnderToolbarInset`).
    private var toolbarStackHeight: CGFloat {
        SafariMetrics.toolbarHeight + extraChromeRowsHeight
    }

    /// Page top inset in points: matches the exact toolbar stack in Default mode, and adds
    /// `ToolbarGlassView.refractiveContentClearance` in Liquid Glass mode so initial page content
    /// and fixed headers sit cleanly below the refractive glass lip instead of getting eaten by it.
    private var webPageTopInset: CGFloat {
        toolbarStackHeight + (BrowserSettings.shared.refractiveGlassToolbar ? ToolbarGlassView.refractiveContentClearance : 0.0)
    }

    private func syncPageTopInset(for tab: BrowserTabEngine, zoomOverride: Double? = nil) {
        tab.setRefractiveGlassToolbar(BrowserSettings.shared.refractiveGlassToolbar)
        if tab.usesNativeTopContentInset {
            // Native Chromium obscured top content inset operates in AppKit points (DIPs), independent of page zoom.
            tab.setPageTopInset(webPageTopInset.rounded())
        } else {
            // Legacy CSS border-top fallback is in CSS px, so divide by page zoom.
            let zoom = max(0.25, zoomOverride ?? tab.pageZoomFactor)
            tab.setPageTopInset((webPageTopInset / CGFloat(zoom)).rounded())
        }
    }

    func tabEngine(_ tab: BrowserTabEngine, didUpdateScrollY scrollY: CGFloat, contentHeight: CGFloat) {
        // A native pinch reports both pan and scale. Process the combined
        // viewport in the scale callback without flashing the scroll thumb.
        if tab === activeTab, pinchMetricsLink == nil {
            nativePullToRefreshController.notifyScrollY(scrollY)
            syncElasticMetrics(for: tab)
        }
        // Real Chromium's SXTopEdgeColorSampler handles scroll-settle sampling cleanly off the main thread
        // with zero work during active scrolling. Only MockBrowserEngine triggers a sample here.
        guard tab === activeTab, !engine.isRealChromium else { return }
        scheduleMockTabColorSample(delay: 0.18)
    }

    func tabEngine(_ tab: BrowserTabEngine, didUpdatePageScale pageScale: CGFloat, isPinching: Bool) {
        if tab === activeTab {
            let zoomed = pageScale > 1.001
            let dockChanged = toolbarFrostView.isShowingFixedHeader != (!zoomed && tab.fixedHeaderColor != nil)
            if dockChanged, !tab.isNativeInternalPage, tabLoadErrors[tab.tabID] == nil {
                applyActiveWebToolbarChrome(for: tab, animated: true)
            }
            if pinchMetricsLink != nil && isPinching {
                pinchMetricsPending = true
            } else {
                syncElasticMetrics(for: tab, isFreshTelemetry: !isPinching)
            }
        }
    }

    func tabEngine(_ tab: BrowserTabEngine, didUpdateProgress progress: Double) {
        guard tab === activeTab else { return }
        tabAddressBar.updateActiveProgress(
            progress,
            isLoading: tab.isLoading,
            url: tabLoadErrors[tab.tabID]?.failedURL ?? tab.currentURL,
            tabID: tab.tabID
        )
    }

    func tabEngine(_ tab: BrowserTabEngine, didUpdateFavicon favicon: NSImage?) {
        // Pages re-announce the same icon (and resizes re-delivered it): a full toolbar rebuild + cache write each time
        // made window resizing stutter. Only a different image (or URL) is news.
        let key = favicon.map { "\(ObjectIdentifier($0).hashValue)|\(tab.currentURL?.absoluteString ?? "")" }
        if let key, lastDeliveredFaviconKey[tab.tabID] == key { return }
        lastDeliveredFaviconKey[tab.tabID] = key
        if !isPrivate, let favicon, let url = tab.currentURL {
            FaviconCache.shared.store(favicon, forURL: url)
        }
        refreshToolbarUI()
    }

    func tabEngine(_ tab: BrowserTabEngine, didReceiveDistractionEventJSON jsonString: String) {
        guard isDistractionControlActive,
              tab.tabID == distractionSessionTabID,
              let data = jsonString.data(using: .utf8),
              let obj = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
              let type = obj["type"] as? String else { return }

        if type == "escape" {
            finishDistractionControl(commit: false)
            return
        }
        if type == "hid", let selector = obj["selector"] as? String, !selector.isEmpty {
            if !distractionSessionSelectors.contains(selector) {
                distractionSessionSelectors.append(selector)
            }
            if let rDict = obj["rect"] as? [String: Any],
               let rx = (rDict["x"] as? NSNumber)?.doubleValue,
               let ry = (rDict["y"] as? NSNumber)?.doubleValue,
               let rw = (rDict["w"] as? NSNumber)?.doubleValue,
               let rh = (rDict["h"] as? NSNumber)?.doubleValue,
               rw > 2, rh > 2 {
                // Convert CSS viewport coordinates (relative to the inset page origin) into
                // flipped `distractionDustOverlayView` coordinates (top-left origin inside `mainPaneView`).
                let webFrameInOverlay = distractionDustOverlayView.convert(tab.contentView.bounds, from: tab.contentView)
                let topInset = tab.usesNativeTopContentInset ? webPageTopInset.rounded() : 0
                let zoom = CGFloat(max(0.25, tab.pageZoomFactor))
                let rectInOverlay = NSRect(
                    x: webFrameInOverlay.minX + CGFloat(rx) * zoom,
                    y: webFrameInOverlay.minY + topInset + CGFloat(ry) * zoom,
                    width: CGFloat(rw) * zoom,
                    height: CGFloat(rh) * zoom
                )
                distractionDustOverlayView.spawnBurst(
                    in: rectInOverlay,
                    surface: tab.currentFrameSurface,
                    surfaceSize: tab.currentFrameSize
                )
            }
            tabAddressBar.setDistractionControlMode(active: true, sessionHiddenCount: distractionSessionSelectors.count)
        }
    }

    func tabEngine(_ tab: BrowserTabEngine, didSampleTopEdgeColor sample: TopEdgeColorSample) {
        if ScrollDebugLog.isEnabled {
            let c = sample.color.usingColorSpace(.sRGB) ?? sample.color
            ScrollDebugLog.write(String(format: "color %.4f edge rgb=%d,%d,%d active=%d scroll=%d", CACurrentMediaTime(),
                Int(c.redComponent * 255), Int(c.greenComponent * 255), Int(c.blueComponent * 255),
                tab === activeTab ? 1 : 0, isTrackpadScrollActive ? 1 : 0))
        }
        guard tab === activeTab else {
            onScreenSampledTabIDs.remove(tab.tabID)
            return
        }
        onScreenSampledTabIDs.insert(tab.tabID)
        // A start/history/inspect page or an error page owns the toolbar palette; the Chromium view under it
        // (about:blank, or the page Back left behind) must not repaint the chrome with its colours.
        guard !tab.isNativeInternalPage, tabLoadErrors[tab.tabID] == nil else { return }
        if deferredRevealWebToolbarSyncTabID == tab.tabID {
            deferredRevealWebToolbarSyncTabID = nil
        }
        if navigationTransitionCoordinator.activeKind == .coldTabSwitch,
           navigationTransitionCoordinator.activeTabID == tab.tabID {
            navigationTransitionCoordinator.completeTransitionIfNeeded(tabID: tab.tabID, fromBFCache: true)
        }
        // The sampler reads the strip right under the toolbar. With a fixed bar docked there that strip *is* the bar as
        // rendered (translucent bars like apple.com's nav show the page through them), which matches it far better
        // than the bar's CSS colour.
        if let effectiveFixed = resolvedFixedHeaderColor(for: tab, sampleOverride: sample.color) {
            let prevTheme = chromeController.currentTheme
            chromeController.apply(sample: TopEdgeColorSample(color: effectiveFixed), animated: true)
            if prevTheme.prefersLightInk == chromeController.currentTheme.prefersLightInk &&
               prevTheme.sampledColor == chromeController.currentTheme.sampledColor {
                syncWebToolbarFrost(fixedColor: effectiveFixed, animated: true)
            }
            return
        }
        let prevTheme = chromeController.currentTheme
        chromeController.apply(sample: sample, animated: true)
        if prevTheme.prefersLightInk == chromeController.currentTheme.prefersLightInk &&
           prevTheme.sampledColor == chromeController.currentTheme.sampledColor {
            syncWebToolbarFrost(fixedColor: nil, animated: true)
        }
    }

    func tabEngine(_ tab: BrowserTabEngine, didUpdateFixedHeaderColor color: NSColor?) {
        guard tab === activeTab, !tab.isNativeInternalPage else { return }
        if deferredRevealWebToolbarSyncTabID == tab.tabID {
            deferredRevealWebToolbarSyncTabID = nil
        }
        if tab.pageScale > 1.001 && !toolbarFrostView.isShowingFixedHeader { return }
        applyActiveWebToolbarChrome(for: tab, animated: true)
    }

    func tabEngine(_ tab: BrowserTabEngine, didUpdateNativeVideo id: String, srcURL: String, rect: NSRect, visible: Bool, autoplay: Bool) {
        if id == "fullscreen-painted" {
            if srcURL == "fs" {
                fsLog("page painted signal (double rAF) at fullscreen size")
                htmlVideoFullscreenController?.notePagePaintedAtFullscreenSize()
                return
            }
            htmlFullscreenPaintedSignalAt = CACurrentMediaTime()
            fsLog("page painted signal (double rAF) at windowed size")
            return
        }
        if id == "fullscreen-will-exit" {
            if let fsController = htmlVideoFullscreenController {
                fsController.beginDeferredPageExit(videoSize: rect.size) { [weak tab] in
                    tab?.executeJavaScriptInAllFrames("window.__sxProceedExitFullscreen && window.__sxProceedExitFullscreen();")
                }
            } else {
                tab.executeJavaScriptInAllFrames("window.__sxProceedExitFullscreen && window.__sxProceedExitFullscreen();")
            }
            return
        }
        if id == "fullscreen-aspect" {
            if rect.width > 1 && rect.height > 1 {
                let ar = rect.width / rect.height
                if ar > 0.2 && ar < 6.0 {
                    htmlFullscreenVideoAspectByTabID[tab.tabID] = (ar, CACurrentMediaTime())
                    if htmlFullscreenTabID == tab.tabID {
                        htmlVideoFullscreenController?.videoAspectRatio = ar
                    }
                }
            }
            return
        }
        if id == "fullscreen-gate" {
            handleHTMLFullscreenEnterGate(for: tab, stillPending: srcURL == "tainted", pageScrollY: rect.minX)
            return
        }
        if id == "fullscreen-blur-frame" {
            receiveHTMLFullscreenBlurFrame(dataURL: srcURL, for: tab)
            return
        }
        if id == "fullscreen-frame" {
            if srcURL == "tainted" {
                handleHTMLFullscreenTaintedStill(for: tab)
            } else {
                receiveHTMLFullscreenVideoStill(dataURL: srcURL, for: tab)
            }
            return
        }
        // Sent by the page script right before `requestFullscreen()`: the element's pre-fullscreen rect.
        if id == "fullscreen-source" {
            fsLog("fullscreen-source rect=\(NSStringFromRect(rect)) active=\(isHTMLFullscreenActive)")
            guard rect.width > 40 && rect.height > 40 else { return }
            if !isHTMLFullscreenActive {
                htmlFullscreenSavedSourceLocalRect = nil
            }
            lastKnownNativeVideoRectByTabID[tab.tabID] = (rect, CACurrentMediaTime())
            if srcURL == "video" { htmlFullscreenSourceFillTabIDs.insert(tab.tabID) } else { htmlFullscreenSourceFillTabIDs.remove(tab.tabID) }
            if !isHTMLFullscreenActive, srcURL == "video", let win = window, win.isVisible {
                let topInset = min(max(0, webPageTopInset), max(0, webContentHost.bounds.height - 60))
                let topOffset = tab.usesNativeTopContentInset ? topInset : 0
                let zoom = max(0.25, CGFloat(tab.pageZoomFactor))
                let w = rect.width * zoom, h = rect.height * zoom
                let x = rect.minX * zoom, yTopDown = rect.minY * zoom + topOffset
                let localRect = NSRect(x: x, y: webContentHost.bounds.height - yTopDown - h, width: w, height: h)
                let visiblePageLocal = NSRect(x: webContentHost.bounds.minX, y: webContentHost.bounds.minY,
                                              width: webContentHost.bounds.width, height: max(1.0, webContentHost.bounds.height - topInset))
                let clipped = localRect.intersection(visiblePageLocal)
                let knownAspect = htmlFullscreenVideoAspectByTabID[tab.tabID].flatMap {
                    (CACurrentMediaTime() - $0.updatedAt < 5.0) ? $0.aspect : nil
                }
                let clippedAR = clipped.height > 1 ? (clipped.width / clipped.height) : 0
                let significantlyCropped = knownAspect.map { abs(clippedAR - $0) / max(0.1, $0) > 0.08 } ?? false
                htmlFullscreenHDRCaptureInFlight = false
                if clipped.width > 40 && clipped.height > 40 && !significantlyCropped && CGPreflightScreenCaptureAccess() {
                    let screenRect = win.convertToScreen(webContentHost.convert(clipped, to: nil))
                    let tabID = tab.tabID
                    let started = CACurrentMediaTime()
                    htmlFullscreenHDRCaptureToken &+= 1
                    let hdrToken = htmlFullscreenHDRCaptureToken
                    htmlFullscreenHDRCaptureInFlight = true
                    HDRWindowFrameCapture.capture(
                        windowNumber: win.windowNumber,
                        windowFrame: win.frame,
                        screenRect: screenRect,
                        scale: win.backingScaleFactor,
                        timeout: 0.10
                    ) { [weak self, weak tab] hdrImage in
                        guard let self else { return }
                        if self.htmlFullscreenHDRCaptureToken == hdrToken {
                            self.htmlFullscreenHDRCaptureInFlight = false
                        }
                        guard let hdrImage else { return }
                        self.fsLog("enter HDR capture \(hdrImage.width)x\(hdrImage.height) in \(Int((CACurrentMediaTime() - started) * 1000))ms")
                        self.receiveHTMLFullscreenCapturedStill(hdrImage, isHDR: true, forTabID: tabID)
                        // If a cross-origin/tainted video was waiting on slow CopyFromSurface only for a still
                        // while the browser placeholder surface is already valid, release enter immediately.
                        if !self.isHTMLFullscreenActive,
                           self.htmlFullscreenPendingTaintedEnterTabID == tabID,
                           self.htmlFullscreenTaintedEnterHasStandby,
                           let tab {
                            self.htmlFullscreenPendingTaintedEnterTabID = nil
                            self.htmlFullscreenTaintedEnterHasStandby = false
                            self.fsLog("enter tainted video -> early release on HDR capture")
                            tab.executeJavaScriptInAllFrames("window.__sxProceedEnterFullscreen && window.__sxProceedEnterFullscreen();")
                        }
                    }
                }
            } else if !isHTMLFullscreenActive {
                htmlFullscreenHDRCaptureInFlight = false
            }
            if htmlFullscreenTabID == tab.tabID, htmlFullscreenSavedSourceLocalRect == nil {
                htmlVideoFullscreenController?.fillsSourceRect = htmlFullscreenSourceFillTabIDs.contains(tab.tabID)
            }
            if isHTMLFullscreenActive && htmlFullscreenTabID == tab.tabID {
                // The fullscreen mode change won the race: lock the rect before the zoom reads it.
                if htmlFullscreenSavedSourceLocalRect == nil {
                    _ = htmlFullscreenSourceScreenRect(for: tab)
                    applyHTMLFullscreenVideoStill()
                }
            }
            return
        }
        // Do not overwrite the pre-fullscreen windowed video rect with fullscreen coordinates.
        if isHTMLFullscreenActive && htmlFullscreenTabID == tab.tabID {
            return
        }
        if visible && rect.width > 40 && rect.height > 40 {
            lastKnownNativeVideoRectByTabID[tab.tabID] = (rect, CACurrentMediaTime())
        } else {
            lastKnownNativeVideoRectByTabID.removeValue(forKey: tab.tabID)
        }
    }

    func tabEngineDidChangeAudioState(_ tab: BrowserTabEngine) {
        guard tabs.contains(where: { $0 === tab }) else { return }
        refreshToolbarUI(animatedTabBar: false)
    }

    func tabEngine(_ tab: BrowserTabEngine, didChangeFullscreenMode fullscreen: Bool) {
        if fullscreen {
            guard tab === activeTab else { return }
            setHTMLFullscreenActive(true, for: tab, toggleWindowIfNeeded: true)
        } else {
            guard isHTMLFullscreenActive, htmlFullscreenTabID == nil || htmlFullscreenTabID == tab.tabID else { return }
            setHTMLFullscreenActive(false, for: tab, toggleWindowIfNeeded: true)
        }
    }

    private func restoreHTMLFullscreenChrome(animated: Bool) {
        htmlFullscreenChromeRestorePending = false
        htmlFullscreenAnimationToken &+= 1
        let token = htmlFullscreenAnimationToken

        if let savedBg = savedWindowBackgroundColorBeforeHTMLFullscreen {
            window?.backgroundColor = savedBg
            savedWindowBackgroundColorBeforeHTMLFullscreen = nil
        }
        if let savedExtBg = savedExtensionBackdropCGColorBeforeHTMLFullscreen {
            extensionBackdropFill.layer?.backgroundColor = savedExtBg
            savedExtensionBackdropCGColorBeforeHTMLFullscreen = nil
        }
        mainPaneView.layer?.backgroundColor = nil
        webContentHost.layer?.backgroundColor = nil

        window?.toolbar?.isVisible = true
        var chromeViews: [NSView] = [
            toolbarBarView,
            toolbarFrostView,
            toolbarSDRClampOverlay,
            verticalRailSDRClampOverlay,
        ]
        if !savedSidebarOpenBeforeHTMLFullscreen && !isSidebarOpen {
            chromeViews.append(sidebarCluster)
        }
        if animated {
            for v in chromeViews {
                v.alphaValue = 0.0
                v.isHidden = false
            }
            if savedSidebarOpenBeforeHTMLFullscreen {
                savedSidebarOpenBeforeHTMLFullscreen = false
                sidebarView.alphaValue = 0.0
                sidebarView.isHidden = false
                mainPaneLeadingConstraint?.constant = SafariMetrics.sidebarDefaultWidth
            }
            updateSeparateTabStripVisibility(animated: false)
            updateVerticalTabRailVisibility(animated: false)
            if !separateTabStripView.isHidden { separateTabStripView.alphaValue = 0.0 }
            if !verticalTabRailView.isHidden { verticalTabRailView.alphaValue = 0.0 }
            for t in tabs {
                syncPageTopInset(for: t)
            }
            window?.contentView?.layoutSubtreeIfNeeded()
            for t in tabs {
                t.contentView.frame = webContentHost.contentFrame
            }

            let fadeViews = chromeViews + [sidebarView, separateTabStripView, verticalTabRailView].filter { !$0.isHidden }
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = 0.20
                ctx.timingFunction = CAMediaTimingFunction(controlPoints: 0.22, 1.0, 0.36, 1.0)
                for v in fadeViews {
                    v.animator().alphaValue = 1.0
                }
            }, completionHandler: { [weak self] in
                guard let self, self.htmlFullscreenAnimationToken == token else { return }
                for v in fadeViews {
                    v.alphaValue = 1.0
                }
            })
        } else {
            for v in chromeViews {
                v.alphaValue = 1.0
                v.isHidden = false
            }
            if savedSidebarOpenBeforeHTMLFullscreen {
                savedSidebarOpenBeforeHTMLFullscreen = false
                sidebarView.alphaValue = 1.0
                sidebarView.isHidden = false
                mainPaneLeadingConstraint?.constant = SafariMetrics.sidebarDefaultWidth
            }
            separateTabStripView.alphaValue = 1.0
            verticalTabRailView.alphaValue = 1.0
            updateSeparateTabStripVisibility(animated: false)
            updateVerticalTabRailVisibility(animated: false)
            for t in tabs {
                syncPageTopInset(for: t)
            }
            window?.contentView?.layoutSubtreeIfNeeded()
            for t in tabs {
                t.contentView.frame = webContentHost.contentFrame
            }
        }
    }

    private func htmlFullscreenSourceScreenRect(for tab: BrowserTabEngine) -> NSRect {
        guard let win = window else { return .zero }
        let hostBounds = webContentHost.bounds
        let topInset = min(max(0, webPageTopInset), max(0, hostBounds.height - 60))
        let visiblePageLocal = NSRect(
            x: hostBounds.minX,
            y: hostBounds.minY,
            width: hostBounds.width,
            height: max(1.0, hostBounds.height - topInset)
        )
        if let saved = htmlFullscreenSavedSourceLocalRect {
            let clipped = saved.intersection(visiblePageLocal)
            if clipped.width > 40 && clipped.height > 40 {
                return win.convertToScreen(webContentHost.convert(clipped, to: nil))
            }
        }
        if let cached = lastKnownNativeVideoRectByTabID[tab.tabID],
           (CACurrentMediaTime() - cached.updatedAt) < 30.0 {
            let zoom = max(0.25, CGFloat(tab.pageZoomFactor))
            let w = cached.rect.width * zoom
            let h = cached.rect.height * zoom
            let x = cached.rect.minX * zoom
            // CSS getBoundingClientRect().top starts at the page viewport, below Chromium's native top inset.
            let yTopDown = cached.rect.minY * zoom + (tab.usesNativeTopContentInset ? topInset : 0)
            let yAppKit = hostBounds.height - yTopDown - h
            let localVideo = NSRect(x: x, y: yAppKit, width: w, height: h).intersection(visiblePageLocal)
            if localVideo.width > 40 && localVideo.height > 40 {
                htmlFullscreenSavedSourceLocalRect = localVideo
                return win.convertToScreen(webContentHost.convert(localVideo, to: nil))
            }
        }
        return win.convertToScreen(webContentHost.convert(visiblePageLocal, to: nil))
    }

    private func fsLog(_ msg: @autoclosure () -> String) {
        guard Self.fsDebugEnabled else { return }
        fputs(String(format: "[vfs %.3f] %@\n", CACurrentMediaTime(), msg()), stderr)
    }

    /// Sent by the page right before `requestFullscreen()` (held until `__sxProceedEnterFullscreen`, <=700 ms). The
    /// placeholder that covers the browser web view through the whole session needs a picture of the page as it is
    /// now; the standby copy is dropped on scroll, and without it the placeholder showed the bare page background
    /// (white) from the click until the hand-back after exit (2026-12-04, busy multi-video page). Copy it here,
    /// before Blink switches to `:fullscreen`. 'tainted': the still handler releases the page after its own crop.
    private func handleHTMLFullscreenEnterGate(for tab: BrowserTabEngine, stillPending: Bool, pageScrollY: CGFloat) {
        let release: () -> Void = { [weak self, weak tab] in
            if self?.htmlFullscreenPendingTaintedEnterTabID == tab?.tabID {
                self?.htmlFullscreenPendingTaintedEnterTabID = nil
                self?.htmlFullscreenTaintedEnterHasStandby = false
            }
            tab?.executeJavaScriptInAllFrames("window.__sxProceedEnterFullscreen && window.__sxProceedEnterFullscreen();")
        }
        let tabID = tab.tabID
        let now = CACurrentMediaTime()
        // Cover the web view before Blink switches: its `:fullscreen` layout (the video window-sized inside the
        // browser window) reached the screen for a frame before the mode change reached us (2026-12-04 recording).
        let coverNow: () -> Void = { [weak self, weak tab] in
            guard let self, let tab, !self.isHTMLFullscreenActive, tab === self.activeTab,
                  let win = self.window, win.isVisible, !win.styleMask.contains(.fullScreen) else { return }
            self.installHTMLFullscreenBrowserPlaceholder(for: tab)
            DispatchQueue.main.asyncAfter(deadline: .now() + 2.0) { [weak self] in
                guard let self, !self.isHTMLFullscreenActive, self.htmlVideoFullscreenController == nil,
                      self.htmlFullscreenPlaceholderTabID == tabID else { return }
                self.fsLog("enter gate: no fullscreen followed, removing placeholder")
                self.removeHTMLFullscreenBrowserPlaceholder(animated: false)
            }
        }
        let haveFresh = htmlFullscreenPreEnterSurface.map { $0.tabID == tabID && now - $0.at < 0.5 } ?? false
        // The page scrolled in the same task as the click more often than not; the browser hears of it later.
        let standbyValid = tab.currentFrameSurface != nil && tab.standbyFrameMatches(scrollY: pageScrollY)
        if stillPending {
            let haveFreshStill = htmlFullscreenVideoStill.map { $0.tabID == tabID && now - $0.at < 1.0 } ?? false
            if standbyValid || haveFresh {
                coverNow()
                htmlFullscreenTaintedEnterHasStandby = true
                if haveFreshStill || !htmlFullscreenSurfaceFallbackInFlight {
                    fsLog("enter gate: tainted with ready still/standby -> proceed")
                    release()
                }
                return
            }
            // If `handleHTMLFullscreenTaintedStill` already kicked off CopyFromSurface, let that single capture
            // populate `htmlFullscreenPreEnterSurface`, install the placeholder, crop the still, and release enter
            // instead of queuing a duplicate second full-page GPU readback behind it.
            if htmlFullscreenSurfaceFallbackInFlight {
                fsLog("enter gate: tainted CopyFromSurface already in flight -> coalesce")
                return
            }
        }
        guard !isHTMLFullscreenActive, window?.isVisible == true, !standbyValid, !haveFresh else {
            fsLog("enter gate: standby=\(standbyValid) active=\(isHTMLFullscreenActive) -> proceed")
            if standbyValid || haveFresh { coverNow() }
            release()
            return
        }
        htmlFullscreenPreEnterSurface = nil
        tab.refreshCurrentFrame { [weak self] surface, _ in
            defer { release() }
            guard let self else { return }
            self.fsLog("enter gate: page copy \(surface != nil ? "ok" : "failed") in \(Int((CACurrentMediaTime() - now) * 1000))ms")
            guard let surface else { return }
            self.htmlFullscreenPreEnterSurface = (tabID, surface, CACurrentMediaTime())
            coverNow()
            // Gate timed out (busy page) and the placeholder is already up without a picture: fill it now.
            if self.htmlFullscreenPlaceholderTabID == tabID, let placeholder = self.htmlFullscreenBrowserPlaceholderLayer,
               placeholder.contents == nil {
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                placeholder.contents = surface
                CATransaction.commit()
            }
        }
    }

    private func handleHTMLFullscreenTaintedStill(for tab: BrowserTabEngine) {
        if let fsController = htmlVideoFullscreenController {
            fsController.noteFallbackStillTainted()
            return
        }
        let tabID = tab.tabID
        let releaseEnter: () -> Void = { [weak self, weak tab] in
            if self?.htmlFullscreenPendingTaintedEnterTabID == tabID {
                self?.htmlFullscreenPendingTaintedEnterTabID = nil
                self?.htmlFullscreenTaintedEnterHasStandby = false
            }
            tab?.executeJavaScriptInAllFrames("window.__sxProceedEnterFullscreen && window.__sxProceedEnterFullscreen();")
        }
        // Enter path for cross-origin/tainted or unloaded video: capture the live windowed page via Chromium Viz
        // CopyFromSurface BEFORE Blink enters :fullscreen, crop directly to the video rect, then release enter.
        guard !htmlFullscreenSurfaceFallbackInFlight else {
            releaseEnter()
            return
        }
        let now = CACurrentMediaTime()
        if let existing = htmlFullscreenVideoStill, existing.tabID == tabID, now - existing.at < 1.0 {
            releaseEnter()
            return
        }
        let hostSize = webContentHost.bounds.size
        guard hostSize.width > 40, hostSize.height > 40 else {
            releaseEnter()
            return
        }
        _ = htmlFullscreenSourceScreenRect(for: tab)
        guard let localVideo = htmlFullscreenSavedSourceLocalRect else {
            releaseEnter()
            return
        }
        htmlFullscreenSurfaceFallbackInFlight = true
        htmlFullscreenPendingTaintedEnterTabID = tabID
        htmlFullscreenTaintedEnterHasStandby = false
        let started = CACurrentMediaTime()
        fsLog("enter tainted video -> CopyFromSurface crop=\(NSStringFromRect(localVideo)) host=\(NSStringFromSize(hostSize))")
        tab.refreshCurrentFrame { [weak self, weak tab] surface, _ in
            guard let self else {
                releaseEnter()
                return
            }
            self.htmlFullscreenSurfaceFallbackInFlight = false
            let shouldRelease = (self.htmlFullscreenPendingTaintedEnterTabID == tabID)
            if let surface {
                self.htmlFullscreenPreEnterSurface = (tabID, surface, CACurrentMediaTime())
                if let cropped = cropIOSurfaceToCGImage(surface, logicalHostSize: hostSize, localAppKitRect: localVideo) {
                    self.fsLog("enter CopyFromSurface still \(cropped.width)x\(cropped.height) in \(Int((CACurrentMediaTime() - started) * 1000))ms")
                    self.receiveHTMLFullscreenCapturedStill(cropped, isHDR: false, forTabID: tabID)
                }
                if !self.isHTMLFullscreenActive, let tab, tab === self.activeTab,
                   let win = self.window, win.isVisible, !win.styleMask.contains(.fullScreen) {
                    if self.htmlFullscreenPlaceholderTabID == tabID,
                       let placeholder = self.htmlFullscreenBrowserPlaceholderLayer {
                        CATransaction.begin()
                        CATransaction.setDisableActions(true)
                        placeholder.contents = surface
                        CATransaction.commit()
                    } else {
                        self.installHTMLFullscreenBrowserPlaceholder(for: tab, freshSurface: surface)
                        DispatchQueue.main.asyncAfter(deadline: .now() + 2.0) { [weak self] in
                            guard let self, !self.isHTMLFullscreenActive, self.htmlVideoFullscreenController == nil,
                                  self.htmlFullscreenPlaceholderTabID == tabID else { return }
                            self.removeHTMLFullscreenBrowserPlaceholder(animated: false)
                        }
                    }
                }
            }
            if shouldRelease {
                releaseEnter()
            }
        }
    }

    private func receiveHTMLFullscreenCapturedStill(_ image: CGImage, isHDR: Bool, forTabID tabID: String) {
        let now = CACurrentMediaTime()
        if let existing = htmlFullscreenVideoStill,
           existing.tabID == tabID, existing.isHDR && !isHDR && (now - existing.at) < 2.0 {
            return
        }
        htmlFullscreenVideoStill = (tabID, image, isHDR, now)
        if tabID == htmlFullscreenPlaceholderTabID || tabID == htmlFullscreenTabID {
            htmlVideoFullscreenController?.receiveVideoStill(image, isHDR: isHDR)
            if !htmlFullscreenTabOverlay.isHidden {
                htmlFullscreenTabOverlay.updateVideoFrame(image)
            }
        }
        applyHTMLFullscreenVideoStill()
    }

    private func receiveHTMLFullscreenBlurFrame(dataURL: String, for tab: BrowserTabEngine) {
        guard isHTMLFullscreenActive,
              !htmlFullscreenTabOverlay.isHidden,
              tab.tabID == htmlFullscreenTabID,
              let comma = dataURL.firstIndex(of: ","), dataURL.hasPrefix("data:image/") else { return }
        let b64 = String(dataURL[dataURL.index(after: comma)...])
        guard let data = Data(base64Encoded: b64),
              let src = CGImageSourceCreateWithData(data as CFData, nil),
              let image = CGImageSourceCreateImageAtIndex(src, 0, [kCGImageSourceShouldCacheImmediately: true] as CFDictionary)
        else { return }
        htmlFullscreenTabOverlay.updateVideoFrame(image)
    }

    private func receiveHTMLFullscreenVideoStill(dataURL: String, for tab: BrowserTabEngine) {
        guard let comma = dataURL.firstIndex(of: ","), dataURL.hasPrefix("data:image/") else { return }
        let b64 = String(dataURL[dataURL.index(after: comma)...])
        // Decode inline: the still is <=1280 px (1-4 ms), and the main thread is busy with the reparent right
        // after, so an async hop landed ~120 ms late and the stale copy showed meanwhile.
        let started = CACurrentMediaTime()
        guard let data = Data(base64Encoded: b64),
              let src = CGImageSourceCreateWithData(data as CFData, nil),
              let image = CGImageSourceCreateImageAtIndex(src, 0, [kCGImageSourceShouldCacheImmediately: true] as CFDictionary)
        else { return }
        fsLog("video still \(image.width)x\(image.height) decoded in \(Int((CACurrentMediaTime() - started) * 1000))ms")
        receiveHTMLFullscreenCapturedStill(image, isHDR: false, forTabID: tab.tabID)
    }

    /// Paints the latest video still over the placeholder's video rect, so the browser window shows the frame
    /// the user just saw (the standby page copy can be ~40 s old: a different scene, or the page-load spinner).
    private func applyHTMLFullscreenVideoStill() {
        let freshEntry = htmlFullscreenVideoStill.flatMap {
            $0.tabID == htmlFullscreenPlaceholderTabID && CACurrentMediaTime() - $0.at < 5.0 ? $0 : nil
        }
        let fresh = freshEntry?.image
        // Blanked: a black player even without a still (the standby page copy has an old frame there).
        guard let placeholder = htmlFullscreenBrowserPlaceholderLayer,
              fresh != nil || htmlFullscreenPlaceholderStillBlanked,
              let rect = htmlFullscreenSavedSourceLocalRect else { return }
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        let layer = htmlFullscreenVideoStillLayer ?? CALayer()
        layer.actions = ["position": NSNull(), "bounds": NSNull(), "contents": NSNull(), "opacity": NSNull()]
        layer.contentsGravity = .resizeAspectFill
        let isHDR = freshEntry?.isHDR == true
        layer.contentsFormat = isHDR ? .RGBA16Float : .RGBA8Uint
        if #available(macOS 14.0, *) {
            layer.preferredDynamicRange = isHDR ? .high : .standard
        }
        layer.masksToBounds = true
        layer.backgroundColor = NSColor.black.cgColor
        layer.frame = rect
        layer.contents = htmlFullscreenPlaceholderStillBlanked ? nil : fresh
        if layer.superlayer !== placeholder { placeholder.addSublayer(layer) }
        htmlFullscreenVideoStillLayer = layer
        CATransaction.commit()
    }

    /// Starts the page's still stream for the exit: the placeholder keeps showing the current picture through
    /// the shrink and the hand-back gap. Stopped on removal. (Chromium stops producing video frames while the
    /// web view changes windows, so the stills freeze there too; the remaining jump is Chromium's repaint time.)
    /// (Pausing the video until the hand-back was tried 2026-11-30 and rejected by the user: looked worse.)
    private func requestHTMLFullscreenExitVideoStill(for tab: BrowserTabEngine?) {
        let target = tab ?? tabs.first(where: { $0.tabID == htmlFullscreenPlaceholderTabID })
        target?.executeJavaScriptInAllFrames("window.__sxFsFrameGrab && window.__sxFsFrameGrab(2500);")
    }

    private func installHTMLFullscreenBrowserPlaceholder(for tab: BrowserTabEngine, freshSurface: IOSurface? = nil) {
        htmlFullscreenPlaceholderTimer?.invalidate()
        htmlFullscreenPlaceholderTimer = nil
        webContentHost.wantsLayer = true
        guard let hostLayer = webContentHost.layer else { return }
        htmlFullscreenBrowserPlaceholderLayer?.removeFromSuperlayer()
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        let placeholder = CALayer()
        placeholder.actions = ["position": NSNull(), "bounds": NSNull(), "opacity": NSNull(), "contents": NSNull()]
        placeholder.frame = hostLayer.bounds
        placeholder.autoresizingMask = [.layerWidthSizable, .layerHeightSizable]
        placeholder.contentsGravity = .resizeAspectFill
        let fallbackBg = (tab.pageBackgroundColor ?? window?.backgroundColor ?? NSColor(srgbRed: 0.08, green: 0.08, blue: 0.08, alpha: 1.0))
        placeholder.backgroundColor = fallbackBg.cgColor
        placeholder.zPosition = 50
        let gateCopy = htmlFullscreenPreEnterSurface.flatMap {
            ($0.tabID == tab.tabID && CACurrentMediaTime() - $0.at < 3.0) ? $0.surface : nil
        }
        if let surface = freshSurface ?? gateCopy ?? tab.currentFrameSurface {
            placeholder.contents = surface
        }
        fsLog("placeholder installed fresh=\(freshSurface != nil) standby=\(freshSurface == nil && tab.currentFrameSurface != nil) gateCopy=\(gateCopy != nil)")
        hostLayer.addSublayer(placeholder)
        htmlFullscreenBrowserPlaceholderLayer = placeholder
        htmlFullscreenPlaceholderTabID = tab.tabID
        htmlFullscreenVideoStillLayer = nil
        htmlFullscreenPlaceholderStillBlanked = false
        applyHTMLFullscreenVideoStill()
        CATransaction.commit()
        CATransaction.flush()
    }

    private func showHTMLFullscreenTabOverlayIfEligible() {
        guard isHTMLFullscreenActive,
              htmlVideoFullscreenController != nil,
              let fsTabID = htmlFullscreenTabID,
              activeTab?.tabID == fsTabID else { return }
        if let still = htmlFullscreenVideoStill, still.tabID == fsTabID {
            htmlFullscreenTabOverlay.updateVideoFrame(still.image)
        }
        htmlFullscreenTabOverlay.isHidden = false
        htmlFullscreenTabOverlay.alphaValue = 1.0
        syncHTMLFullscreenTabOverlayStream()
    }

    private func hideHTMLFullscreenTabOverlay() {
        let wasVisible = !htmlFullscreenTabOverlay.isHidden
        htmlFullscreenTabOverlay.isHidden = true
        htmlFullscreenTabOverlay.alphaValue = 1.0
        htmlFullscreenTabOverlay.clearVideoFrame()
        if wasVisible {
            syncHTMLFullscreenTabOverlayStream()
        }
    }

    /// Streams low-res (~160 px) live frames from the fullscreen `<video>` ONLY while the owning browser
    /// window is actually visible on screen (e.g. user switched back to Desktop 1 while video plays in Space 2).
    private func syncHTMLFullscreenTabOverlayStream() {
        let fsTab = tabs.first(where: { $0.tabID == htmlFullscreenTabID })
        let shouldStream = isHTMLFullscreenActive
            && htmlVideoFullscreenController != nil
            && !htmlFullscreenTabOverlay.isHidden
            && (window?.isVisible == true)
            && (window?.occlusionState.contains(.visible) == true)
        fsTab?.executeJavaScriptInAllFrames("window.__sxFsBlurPreview && window.__sxFsBlurPreview(\(shouldStream ? "true" : "false"));")
    }

    private func exitHTMLFullscreenFromTabOverlay() {
        hideHTMLFullscreenTabOverlay()
        guard let targetTab = tabs.first(where: { $0.tabID == htmlFullscreenTabID }) ?? activeTab else { return }
        targetTab.exitHTMLFullscreen()
        setHTMLFullscreenActive(false, for: targetTab, toggleWindowIfNeeded: true)
    }

    private func removeHTMLFullscreenBrowserPlaceholder(animated: Bool = false) {
        hideHTMLFullscreenTabOverlay()
        htmlFullscreenPlaceholderTimer?.invalidate()
        htmlFullscreenPlaceholderTimer = nil
        guard let placeholder = htmlFullscreenBrowserPlaceholderLayer else { return }
        htmlFullscreenBrowserPlaceholderLayer = nil
        htmlFullscreenVideoStillLayer = nil
        htmlFullscreenVideoStill = nil
        htmlFullscreenPlaceholderTabID = nil
        htmlFullscreenPlaceholderStillBlanked = false
        if animated {
            CATransaction.begin()
            CATransaction.setAnimationDuration(0.14)
            CATransaction.setAnimationTimingFunction(CAMediaTimingFunction(name: .easeOut))
            CATransaction.setCompletionBlock {
                placeholder.removeFromSuperlayer()
            }
            let fade = CABasicAnimation(keyPath: "opacity")
            fade.preferFullRefreshRate()
            fade.fromValue = 1.0
            fade.toValue = 0.0
            fade.duration = 0.14
            fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
            fade.fillMode = .forwards
            fade.isRemovedOnCompletion = false
            placeholder.opacity = 0.0
            placeholder.add(fade, forKey: "sxPlaceholderFade")
            CATransaction.commit()
            // Belt-and-suspenders: guarantee detachment even if a nested CATransaction drops completion.
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.22) {
                if placeholder.superlayer != nil {
                    placeholder.removeFromSuperlayer()
                }
            }
        } else {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            placeholder.removeAllAnimations()
            placeholder.removeFromSuperlayer()
            CATransaction.commit()
        }
    }

    /// True when the copied page is pure white across the video rect (no frame yet: Chromium's blank surface).
    /// Without a video rect it samples the page centre band.
    private static func surfaceLooksUnpainted(_ surface: IOSurface, videoRect: NSRect?, hostSize: NSSize) -> Bool {
        let w = IOSurfaceGetWidth(surface), h = IOSurfaceGetHeight(surface)
        guard w > 0, h > 0, hostSize.width > 0, hostSize.height > 0,
              IOSurfaceGetBytesPerElement(surface) == 4 else { return false }
        let sx = CGFloat(w) / hostSize.width, sy = CGFloat(h) / hostSize.height
        let r = videoRect ?? NSRect(x: hostSize.width * 0.25, y: hostSize.height * 0.3,
                                    width: hostSize.width * 0.5, height: hostSize.height * 0.4)
        guard IOSurfaceLock(surface, .readOnly, nil) == kIOReturnSuccess else { return false }
        defer { IOSurfaceUnlock(surface, .readOnly, nil) }
        let base = IOSurfaceGetBaseAddress(surface).assumingMemoryBound(to: UInt8.self)
        let rowBytes = IOSurfaceGetBytesPerRow(surface)
        for fy in [0.2, 0.35, 0.5, 0.65, 0.8] {
            for fx in [0.2, 0.35, 0.5, 0.65, 0.8] {
                // AppKit y-up host coordinates -> y-down surface rows.
                let px = Int((r.minX + r.width * fx) * sx), py = Int((hostSize.height - (r.minY + r.height * fy)) * sy)
                guard px >= 0, px < w, py >= 0, py < h else { continue }
                let p = base + py * rowBytes + px * 4
                if p[0] < 245 || p[1] < 245 || p[2] < 245 { return false }
            }
        }
        return true
    }

    private func scheduleHTMLFullscreenPlaceholderRemoval(for returnedTab: BrowserTabEngine) {
        htmlFullscreenPlaceholderTimer?.invalidate()
        let targetSize = webContentHost.contentFrame.size
        let started = CACurrentMediaTime()
        var matchedAt: CFTimeInterval?
        // Paint barrier: Chromium drops its displayed surface when the web view changes windows, and the first
        // frame at the windowed size took 0.03-1 s on YouTube under load (white after the placeholder left; a
        // size match is not a paint). Primary signal: the page's double rAF at the windowed size
        // (`__sxFsNotifyPainted`, matched the real end of white within ~20 ms in recordings). Fallback when it
        // doesn't come: a surface copy with a non-white video area. That copy itself takes ~350 ms, and holding the
        // frozen placeholder that long made the video visibly jump ahead when it left, so it only starts at 0.6 s.
        var paintedAt: CFTimeInterval?
        var copyInFlight = false
        var lastCopyAt: CFTimeInterval = 0
        let videoRect = htmlFullscreenSavedSourceLocalRect
        let hostSize = webContentHost.contentFrame.size
        let timer = Timer(timeInterval: 1.0 / 60.0, repeats: true) { [weak self, weak returnedTab] t in
            guard let self else { t.invalidate(); return }
            if self.isHTMLFullscreenActive {
                t.invalidate()
                self.htmlFullscreenPlaceholderTimer = nil
                return
            }
            let now = CACurrentMediaTime()
            if let tab = returnedTab {
                let shown = tab.displayedContentFrameSize
                if matchedAt == nil,
                   abs(shown.width - targetSize.width) < 2.0,
                   abs(shown.height - targetSize.height) < 2.0 {
                    matchedAt = now
                    self.fsLog("returned tab size matched after \(Int((now - started) * 1000))ms")
                }
                if paintedAt == nil, !copyInFlight, now - lastCopyAt >= 0.05,
                   self.htmlFullscreenPaintedSignalAt == nil, now - started >= 1.4 {  // after the page's settle window (<=1.2 s)
                    copyInFlight = true
                    lastCopyAt = now
                    tab.refreshCurrentFrame { surface, _ in
                        copyInFlight = false
                        guard let surface else { return }
                        if Self.surfaceLooksUnpainted(surface, videoRect: videoRect, hostSize: hostSize) {
                            tab.clearStandbyFrame()
                            self.fsLog("returned tab copy still blank after \(Int((CACurrentMediaTime() - started) * 1000))ms")
                            return
                        }
                        paintedAt = CACurrentMediaTime()
                        self.fsLog("returned tab painted after \(Int((paintedAt! - started) * 1000))ms")
                    }
                }
            }
            // One frame of margin after the rAF signal, and never remove before the fullscreen window has finished
            // exiting its Space (since the tab may be returned early in parallel with the Space exit slide).
            let fsWindowGone = self.htmlVideoFullscreenController == nil || !(self.htmlVideoFullscreenController?.window?.isVisible ?? false)
            let signalled = self.htmlFullscreenPaintedSignalAt.map { now - $0 >= 0.017 } ?? false
            let copied = paintedAt.map { now - $0 >= 0.017 } ?? false
            // A non-blank copy is a paint proof on its own (the size match may never be reported on a busy page).
            let settled = fsWindowGone && ((matchedAt != nil && signalled) || copied)
            let debugNoHold = fsWindowGone && ProcessInfo.processInfo.environment["SAFARIUM_FS_DEBUG_NO_HOLD"] == "1" && matchedAt != nil
            // No paint proof yet: a busy page (laggy YouTube) can take well over 1.5 s to produce its first windowed
            // frame, and lifting the placeholder on a timer showed Chromium's blank surface (~200 ms white/grey
            // flash ~1.3 s after the exit slide). Keep the frozen picture until the rAF signal or a non-blank copy
            // proves a frame; give up only when nothing can be proven (no tab / copies keep failing).
            let unprovable = returnedTab == nil || (fsWindowGone && (now - started) >= 4.0)
            guard settled || debugNoHold || unprovable || (now - started) >= 6.0 else { return }
            t.invalidate()
            self.htmlFullscreenPlaceholderTimer = nil
            self.fsLog("placeholder removal after \(Int((now - started) * 1000))ms matched=\(matchedAt != nil) signal=\(self.htmlFullscreenPaintedSignalAt.map { Int(($0 - started) * 1000) } ?? -1) copy=\(paintedAt.map { Int(($0 - started) * 1000) } ?? -1)")
            self.removeHTMLFullscreenBrowserPlaceholder(animated: true)
            self.htmlVideoFullscreenController?.hideExitOverlay()
            returnedTab?.executeJavaScriptInAllFrames("window.__sxFsStillStop && window.__sxFsStillStop(); window.__sxFsStillPeriodic && window.__sxFsStillPeriodic(false);")
        }
        RunLoop.main.add(timer, forMode: .common)
        htmlFullscreenPlaceholderTimer = timer
    }

    private func launchDedicatedHTMLVideoFullscreen(tab: BrowserTabEngine, win: NSWindow, screen: NSScreen, freshSurface: IOSurface?) {
        // Pause top-edge GPU readbacks & preview snapshots while in dedicated video fullscreen so
        // CopyFromSurface never demotes the HDR video overlay (brightness flicker) or stalls zoom frames.
        tab.setAutomaticTopEdgeSamplingEnabled(false)
        tab.setPreviewSnapshotPaused(true)
        installHTMLFullscreenBrowserPlaceholder(for: tab, freshSurface: freshSurface)
        tab.setPageTopInset(0)


                htmlVideoFullscreenController?.cancelImmediately()
                let fsController = HTMLVideoFullscreenWindowController(screen: screen)
                fsController.fillsSourceRect = htmlFullscreenSavedSourceLocalRect != nil && htmlFullscreenSourceFillTabIDs.contains(tab.tabID)
                if let aspectEntry = htmlFullscreenVideoAspectByTabID[tab.tabID],
                   CACurrentMediaTime() - aspectEntry.updatedAt < 10.0 {
                    fsController.videoAspectRatio = aspectEntry.aspect
                }
                htmlVideoFullscreenController = fsController
                fsController.browserWindow = win
                fsController.onExitStillAnchored = { [weak self] in
                    guard let self else { return }
                    self.htmlFullscreenPlaceholderStillBlanked = true
                    self.applyHTMLFullscreenVideoStill()
                }
                fsController.onWillStartLiveExit = { [weak self, weak tab] in
                    self?.hideHTMLFullscreenTabOverlay()
                    self?.requestHTMLFullscreenExitVideoStill(for: tab)
                }
                fsController.onExitStillLanded = { [weak self] in
                    guard let self, self.htmlFullscreenPlaceholderStillBlanked else { return }
                    self.htmlFullscreenPlaceholderStillBlanked = false
                    self.applyHTMLFullscreenVideoStill()
                }
                fsController.onExitHDRStillCaptured = { [weak self, weak tab] image, isHDR in
                    guard let self, let tab else { return }
                    self.receiveHTMLFullscreenCapturedStill(image, isHDR: isHDR, forTabID: tab.tabID)
                }
                fsController.onRequestFallbackExitStill = { [weak self, weak tab] in
                    self?.requestHTMLFullscreenExitVideoStill(for: tab)
                }
                // The enter still usually lands before the controller exists: it is the frozen frame for enter zoom.
                if let still = htmlFullscreenVideoStill, still.tabID == tab.tabID, CACurrentMediaTime() - still.at < 2.0 {
                    fsController.receiveVideoStill(still.image, isHDR: still.isHDR)
                }

                // The page's still stream only feeds the placeholder during the prep; stop its canvas readbacks of
                // the HDR video before the zoom shows the live video (a black first zoom frame was seen with it on).
                fsController.onWillStartEnterZoom = { [weak tab] in
                    tab?.executeJavaScriptInAllFrames("window.__sxFsStillStop && window.__sxFsStillStop();")
                }
                fsController.onDidFinishEnter = { [weak self, weak tab, weak fsController] in
                    tab?.executeJavaScript("window.__sxFsStillPeriodic && window.__sxFsStillPeriodic(true);")
                    guard let self, let fsController, self.htmlVideoFullscreenController === fsController else { return }
                    self.showHTMLFullscreenTabOverlayIfEligible()
                }
                fsController.onUserInitiatedExit = { [weak self, weak tab] in
                    guard let self else { return }
                    self.hideHTMLFullscreenTabOverlay()
                    self.requestHTMLFullscreenExitVideoStill(for: tab)
                    self.isHTMLFullscreenActive = false
                    self.htmlFullscreenTabID = nil
                    self.enteredMacFullScreenForHTMLVideo = false
                    tab?.exitHTMLFullscreen()
                }
                fsController.onPrepareTabForWindowedReturn = { [weak self] tab in
                    guard let self, self.tabs.contains(where: { $0.tabID == tab.tabID }) else { return }
                    self.hideHTMLFullscreenTabOverlay()
                    // Pre-size the hidden tab to its windowed dimensions during `preShrinkExit` (before the Space
                    // slide starts) so Blink completes windowed YouTube relayout before WindowServer slides Spaces.
                    self.syncPageTopInset(for: tab)
                    let targetSize = self.webContentHost.contentFrame.size
                    if targetSize.width > 40, targetSize.height > 40 {
                        tab.contentView.frame = NSRect(origin: .zero, size: targetSize)
                    }
                }
                fsController.onReturnTabToBrowser = { [weak self] returnedTab in
                    guard let self, self.tabs.contains(where: { $0.tabID == returnedTab.tabID }) else { return }
                    self.hideHTMLFullscreenTabOverlay()
                    self.syncPageTopInset(for: returnedTab)
                    if returnedTab.contentView.superview !== self.webContentHost {
                        returnedTab.attach(to: self.webContentHost)
                    }
                    returnedTab.contentView.frame = self.webContentHost.contentFrame
                    let isStillActive = (self.activeTab === returnedTab)
                    self.setTabViewVisible(returnedTab, visible: isStillActive)
                    if isStillActive {
                        self.webContentHost.sortSubviews({ v1, v2, ctx in
                            let target = Unmanaged<NSView>.fromOpaque(ctx!).takeUnretainedValue()
                            if v1 === target { return .orderedDescending }
                            if v2 === target { return .orderedAscending }
                            return .orderedSame
                        }, context: Unmanaged.passUnretained(returnedTab.contentView).toOpaque())
                    }
                    self.htmlFullscreenPaintedSignalAt = nil
                    returnedTab.executeJavaScript("window.__sxFsNotifyPainted && window.__sxFsNotifyPainted(\(Int(self.webContentHost.contentFrame.width)));")
                    self.scheduleHTMLFullscreenPlaceholderRemoval(for: returnedTab)
                }
                fsController.onDidFinishExit = { [weak self, weak tab] in
                    guard let self else { return }
                    self.hideHTMLFullscreenTabOverlay()
                    self.htmlVideoFullscreenController = nil
                    self.htmlFullscreenSavedSourceLocalRect = nil
                    self.htmlFullscreenPreEnterSurface = nil
                    self.htmlFullscreenHDRCaptureInFlight = false
                    self.htmlFullscreenPendingTaintedEnterTabID = nil
                    self.htmlFullscreenTaintedEnterHasStandby = false
                    self.enteredMacFullScreenForHTMLVideo = false
                    self.privateResignTime = nil
                    // If `onReturnTabToBrowser` was skipped (e.g. failed/cancelled enter or exit), never leave
                    // the browser placeholder layer stranded over `webContentHost`.
                    if self.htmlFullscreenPlaceholderTimer == nil && self.htmlFullscreenBrowserPlaceholderLayer != nil {
                        self.removeHTMLFullscreenBrowserPlaceholder(animated: false)
                    }
                    self.window?.makeKeyAndOrderFront(nil)
                    if let tab, tab === self.activeTab {
                        tab.focusWebContent()
                    }
                    if !self.privateLockFocusIsWithinWindow {
                        self.schedulePrivateAutoLock()
                    }
                    // Defer preview snapshot & top-edge GPU readbacks slightly until the placeholder fade finishes
                    // so CopyFromSurface never stalls the exit reveal.
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) { [weak tab] in
                        tab?.setPreviewSnapshotPaused(false)
                        tab?.setAutomaticTopEdgeSamplingEnabled(true)
                    }
                }

                fsController.beginEnter(tab: tab, screen: screen, browserWindowNumber: win.windowNumber) { [weak self, weak tab] in
                    guard let self, let tab else { return .zero }
                    return self.htmlFullscreenSourceScreenRect(for: tab)
                }
    }

    private func setHTMLFullscreenActive(_ active: Bool, for tab: BrowserTabEngine?, toggleWindowIfNeeded: Bool) {
        guard active != isHTMLFullscreenActive else { return }
        isHTMLFullscreenActive = active
        updateSetupBannerLayout()
        htmlFullscreenTabID = active ? tab?.tabID : nil
        htmlFullscreenAnimationToken &+= 1
        let token = htmlFullscreenAnimationToken
        inWindowVideoZoom.attach(to: tab)
        inWindowVideoZoom.reset()

        if active {
            privateAutoLockTimer?.invalidate()
            privateAutoLockTimer = nil
            privateResignTime = nil
            htmlFullscreenChromeRestorePending = false
            pendingExitMacFullScreenAfterEnter = false
            dismissAddressBarPopover()
            extensionPopoverController.close()
            tabHoverPreviewController.dismiss(animated: false)
            elasticScrollEngine.resetImmediately()

            // Native macOS Safari video fullscreen: keep the browser window completely intact on Desktop 1
            // while a dedicated fullscreen NSWindow lifts the video out and zooms smoothly into a new Space.
            if toggleWindowIfNeeded,
               let win = window, win.isVisible, !win.styleMask.contains(.fullScreen),
               let tab, !tab.isNativeInternalPage,
               let screen = win.screen ?? NSScreen.main {
                enteredMacFullScreenForHTMLVideo = true
                htmlFullscreenSavedSourceLocalRect = nil
                _ = htmlFullscreenSourceScreenRect(for: tab)
                // Cover the browser web view immediately so Blink's `:fullscreen` layout never flashes full-window
                // inside the browser window while we wait briefly for the captured frame + source rect.
                installHTMLFullscreenBrowserPlaceholder(for: tab, freshSurface: nil)
                htmlFullscreenLaunchPending = true
                let waitStart = CACurrentMediaTime()
                func attempt() {
                    guard htmlFullscreenLaunchPending, htmlFullscreenAnimationToken == token, isHTMLFullscreenActive,
                          tabs.contains(where: { $0 === tab }) else { return }
                    let now = CACurrentMediaTime()
                    let maxWait: TimeInterval = htmlFullscreenSurfaceFallbackInFlight ? 0.36 : 0.12
                    let stillEntry = htmlFullscreenVideoStill.flatMap { ($0.tabID == tab.tabID && now - $0.at < 1.0) ? $0 : nil }
                    let haveStill = stillEntry != nil && (!htmlFullscreenHDRCaptureInFlight || stillEntry!.isHDR)
                    let haveRect = lastKnownNativeVideoRectByTabID[tab.tabID].map { now - $0.updatedAt < 1.0 } ?? false
                    guard (haveStill && haveRect) || (now - waitStart) >= maxWait else {
                        DispatchQueue.main.asyncAfter(deadline: .now() + 0.005) { attempt() }
                        return
                    }
                    htmlFullscreenLaunchPending = false
                    if htmlFullscreenSavedSourceLocalRect == nil { _ = htmlFullscreenSourceScreenRect(for: tab) }
                    fsLog("launch after waiting \(Int((now - waitStart) * 1000))ms still=\(stillEntry != nil) hdr=\(stillEntry?.isHDR == true) rect=\(haveRect)")
                    launchDedicatedHTMLVideoFullscreen(tab: tab, win: win, screen: screen, freshSurface: nil)
                }
                attempt()
                return
            }

            // In-window HTML fullscreen does not lift the tab out of `webContentHost`: remove any
            // pre-installed enter-gate placeholder immediately so it can never freeze the view.
            removeHTMLFullscreenBrowserPlaceholder(animated: false)

            if savedWindowBackgroundColorBeforeHTMLFullscreen == nil {
                savedWindowBackgroundColorBeforeHTMLFullscreen = window?.backgroundColor ?? .white
            }
            if savedExtensionBackdropCGColorBeforeHTMLFullscreen == nil {
                savedExtensionBackdropCGColorBeforeHTMLFullscreen = extensionBackdropFill.layer?.backgroundColor
            }
            // Cinema-black backdrop eliminates any white edge flash while the window & GPU video surface resize.
            window?.backgroundColor = .black
            extensionBackdropFill.layer?.backgroundColor = NSColor.black.cgColor
            mainPaneView.layer?.backgroundColor = NSColor.black.cgColor
            webContentHost.layer?.backgroundColor = NSColor.black.cgColor

            // Collapse sidebar layout immediately before zoom starts so video never jumps horizontally mid-animation.
            if isSidebarOpen {
                savedSidebarOpenBeforeHTMLFullscreen = true
                sidebarView.isHidden = true
                mainPaneLeadingConstraint?.constant = 0
            }

            let willEnterMacFS = toggleWindowIfNeeded && (window?.isVisible == true) && (window?.styleMask.contains(.fullScreen) == false)
            // When scaling `mainPaneView` into macOS Full Screen on GPU, hide chrome immediately so the toolbar
            // never stretches 1.7x during the zoom; when staying in the same Space, crossfade chrome smoothly.
            let animateChromeFade = (window?.isVisible == true) && !willEnterMacFS
            let hideChromeNow = { [weak self] in
                guard let self else { return }
                self.toolbarBarView.isHidden = true
                self.sidebarCluster.isHidden = true
                self.toolbarFrostView.isHidden = true
                self.toolbarBottomHairline.isHidden = true
                self.toolbarSDRClampOverlay.isHidden = true
                self.verticalRailSDRClampOverlay.isHidden = true
                self.findBarView.isHidden = true
                self.updateSeparateTabStripVisibility(animated: false)
                self.updateVerticalTabRailVisibility(animated: false)
                self.window?.toolbar?.isVisible = false
                tab?.setPageTopInset(0)
                self.window?.contentView?.layoutSubtreeIfNeeded()
                for t in self.tabs {
                    t.contentView.frame = self.webContentHost.contentFrame
                }
            }

            if animateChromeFade {
                let fadeTargets: [NSView] = [
                    toolbarBarView,
                    toolbarFrostView,
                    toolbarBottomHairline,
                    toolbarSDRClampOverlay,
                    verticalRailSDRClampOverlay,
                    findBarView,
                    separateTabStripView,
                    verticalTabRailView,
                ].filter { !$0.isHidden }
                window?.toolbar?.isVisible = false
                tab?.setPageTopInset(0)
                window?.contentView?.layoutSubtreeIfNeeded()
                for t in tabs {
                    t.contentView.frame = webContentHost.contentFrame
                }
                NSAnimationContext.runAnimationGroup({ ctx in
                    ctx.duration = 0.14
                    ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
                    for v in fadeTargets {
                        v.animator().alphaValue = 0.0
                    }
                }, completionHandler: { [weak self] in
                    guard let self, self.htmlFullscreenAnimationToken == token, self.isHTMLFullscreenActive else { return }
                    for v in fadeTargets {
                        v.alphaValue = 1.0
                    }
                    hideChromeNow()
                })
            } else {
                hideChromeNow()
            }

            if toggleWindowIfNeeded, let win = window, win.isVisible, !win.styleMask.contains(.fullScreen) {
                savedWindowedFrameBeforeHTMLFullscreen = win.frame
                enteredMacFullScreenForHTMLVideo = true
                if isFullScreenTransitionInFlight {
                    pendingEnterMacFullScreenAfterExit = true
                } else {
                    toggleHTMLFullscreenWindow(win, entering: true)
                }
            } else {
                enteredMacFullScreenForHTMLVideo = false
            }
        } else {
            hideHTMLFullscreenTabOverlay()
            pendingEnterMacFullScreenAfterExit = false
            if htmlFullscreenLaunchPending {
                // Exited while waiting for the page's rect/still: nothing was reparented or hidden yet.
                htmlFullscreenLaunchPending = false
                enteredMacFullScreenForHTMLVideo = false
                htmlFullscreenSavedSourceLocalRect = nil
                removeHTMLFullscreenBrowserPlaceholder(animated: false)
                return
            }
            if let fsController = htmlVideoFullscreenController {
                enteredMacFullScreenForHTMLVideo = false
                if let s = htmlFullscreenVideoStill, s.tabID == (tab?.tabID ?? htmlFullscreenPlaceholderTabID),
                   CACurrentMediaTime() - s.at < 0.6 {
                    // Already captured a fresh exit still in `beginDeferredPageExit` / `userRequestedExit`.
                } else {
                    requestHTMLFullscreenExitVideoStill(for: tab)
                }
                fsController.beginExit()
                return
            }
            removeHTMLFullscreenBrowserPlaceholder(animated: false)
            let shouldExitMacFS = toggleWindowIfNeeded && enteredMacFullScreenForHTMLVideo
            enteredMacFullScreenForHTMLVideo = false

            if shouldExitMacFS, let win = window {
                if win.styleMask.contains(.fullScreen) && !isFullScreenTransitionInFlight {
                    // Restore page top inset now so YouTube's watch-page header lands cleanly below the
                    // toolbar band, while keeping chrome hidden until `windowDidExitFullScreen` completes.
                    for t in tabs {
                        syncPageTopInset(for: t)
                    }
                    htmlFullscreenChromeRestorePending = true
                    toggleHTMLFullscreenWindow(win, entering: false)
                    return
                } else if isFullScreenTransitionInFlight {
                    for t in tabs {
                        syncPageTopInset(for: t)
                    }
                    htmlFullscreenChromeRestorePending = true
                    pendingExitMacFullScreenAfterEnter = true
                    return
                }
            }

            restoreHTMLFullscreenChrome(animated: window?.isVisible == true)
            if !privateLockFocusIsWithinWindow {
                schedulePrivateAutoLock()
            }
        }
    }

    func tabEngine(_ tab: BrowserTabEngine, didRequestNewTabWithURL url: URL) {
        tabEngine(tab, didRequestOpenURL: url, disposition: .newTabDefault)
    }

    /// A tab the page itself opened (target=_blank link, window.open) comes to the front, as in
    /// Safari; "When a new tab or window opens, make it active" only governs ⌘-clicks. Chromium
    /// reports ⌘⇧-click on a target=_blank link with the same disposition, so a held ⌘ keeps the
    /// preference semantics (⇧ inverts it).
    static func activatesPageOpenedTab(modifiers: NSEvent.ModifierFlags, activatePref: Bool) -> Bool {
        guard modifiers.contains(.command) else { return true }
        return modifiers.contains(.shift) != activatePref
    }

    /// Every page/engine request to open a URL in a new tab or window lands in `tabEngine(_:didRequestOpenURL:)` or
    /// the runtime new-tab notification. One user action (Open Link in New Tab, ⌘-click, target=_blank) must never
    /// yield two tabs, whichever Chromium callbacks fire for it, so a repeat of the same URL this soon is dropped.
    /// Each drop is logged with both sources so the path that fired twice can be read from Console ("[TabOpen]").
    static let duplicateOpenRequestWindow: CFTimeInterval = 0.6
    typealias OpenRequestRecord = (url: String, source: String, time: CFTimeInterval)
    private var recentOpenRequests: [OpenRequestRecord] = []

    static func admitsOpenRequest(
        for url: URL,
        source: String,
        history: inout [OpenRequestRecord],
        now: CFTimeInterval = CACurrentMediaTime()
    ) -> Bool {
        history.removeAll { now - $0.time > duplicateOpenRequestWindow || now < $0.time }
        let key = url.absoluteString
        if let prior = history.first(where: { $0.url == key }) {
            NSLog("[TabOpen] dropped duplicate open request host=%@ source=%@ %.0f ms after source=%@",
                  url.host ?? "-", source, (now - prior.time) * 1000.0, prior.source)
            return false
        }
        history.append((key, source, now))
        return true
    }

    private func admitsOpenRequest(for url: URL, source: String) -> Bool {
        Self.admitsOpenRequest(for: url, source: source, history: &recentOpenRequests)
    }

    func tabEngine(_ tab: BrowserTabEngine, didRequestOpenURL url: URL, disposition: TabOpenDisposition) {
        guard admitsOpenRequest(for: url, source: "tab.\(disposition)") else { return }
        extensionPopoverController.close()
        let activatePref = BrowserSettings.shared.activateNewTabsOnOpen
        switch disposition {
        case .newBackgroundTab:
            createNewTab(url: url, activate: activatePref, openedFromLink: true, openerTabID: tab.tabID)
        case .newForegroundTab:
            createNewTab(url: url, activate: !activatePref, openedFromLink: true, openerTabID: tab.tabID)
        case .newWindow:
            (NSApp.delegate as? AppDelegate)?.openNewWindow(url: url, isPrivate: isPrivate)
        case .offTheRecord:
            (NSApp.delegate as? AppDelegate)?.openNewWindow(url: url, isPrivate: true)
        case .newTabDefault:
            if BrowserSettings.shared.openPagesInTabsMode == 2 {
                (NSApp.delegate as? AppDelegate)?.openNewWindow(url: url, isPrivate: isPrivate)
            } else {
                // Global modifier state: only meaningful while Safarium is the active app (⌘ held for another app,
                // or during tests, must not send a page-opened tab to the background).
                createNewTab(url: url, activate: Self.activatesPageOpenedTab(
                    modifiers: NSApp.isActive ? NSEvent.modifierFlags : [], activatePref: activatePref),
                    openedFromLink: true, openerTabID: tab.tabID)
            }
        }
    }

    func tabEngine(_ tab: BrowserTabEngine, didStartDownload item: BrowserDownloadItem) {
        downloadController.handleDownloadStarted(item, fromOriginInWindow: lastMouseDownInWindow)
        guard !item.isCanceled, item.isInProgress || item.isPaused || item.isComplete else { return }
        if downloadHosts.values.contains(where: { $0 === tab }) {
            if !item.isComplete { downloadHosts[item.id] = tab }
            return
        }
        guard tabs.count > 1, linkOpenedTabIDs.contains(tab.tabID),
              !pinnedTabIDs.contains(tab.tabID), !tab.canGoBack, tab.hasBlankMainFrame,
              let index = tabs.firstIndex(where: { $0 === tab }) else { return }
        downloadHosts[item.id] = tab
        closeTab(at: index, keepOverviewOpen: isTabOverviewCurrentlyOpen)
        if item.isComplete { releaseDownloadHost(item.id) }
    }

    private func releaseDownloadHost(_ id: UInt32) {
        guard let host = downloadHosts.removeValue(forKey: id),
              !downloadHosts.values.contains(where: { $0 === host }) else { return }
        host.closeTab()
    }

    func tabEngine(_ tab: BrowserTabEngine, didUpdateDownload item: BrowserDownloadItem) {
        downloadController.handleDownloadUpdated(item)
        if item.isComplete || item.isCanceled { releaseDownloadHost(item.id) }
        if item.isComplete,
           !item.isCanceled,
           BrowserSettings.shared.openSafeFilesAfterDownloading,
           let path = item.fullPath, !path.isEmpty,
           BrowserSettings.shared.isSafeDownloadFile(atPath: path),
           autoOpenedDownloadIDs.insert(item.id).inserted {
            NSWorkspace.shared.open(URL(fileURLWithPath: path))
        }
    }

    func tabEngine(_ tab: BrowserTabEngine, didUpdateOverscrollY overscrollY: CGFloat, armed: Bool) {
        guard tab.tabID == activeTab?.tabID else { return }
        guard !nativePullToRefreshController.isOwningGesture && nativePullToRefreshController.overscrollOffset <= 0.05 else {
            return
        }
        webViewportScrollerView.updateOverscrollY(overscrollY)
        let pageBg = tab.pageBackgroundColor
        let effectiveBg = (pageBg?.alphaComponent ?? 0) > 0.5 ? pageBg! : defaultWebPrepaintCanvasColor
        nativePullToRefreshController.updateOverscroll(
            overscrollY,
            isReloadableWebPage: !tab.isNativeInternalPage,
            topInset: isHTMLFullscreenActive ? 0 : toolbarStackHeight,
            pageBackground: effectiveBg
        )
    }

    func tabEngine(_ tab: BrowserTabEngine, didUpdateOverscrollX overscrollX: CGFloat, deltaX: CGFloat) {
        guard tab.tabID == activeTab?.tabID, !tab.isNativeInternalPage else { return }
        swipeNavigationController.handleCompositorHorizontalOverscroll(accumulatedX: overscrollX, deltaX: deltaX)
    }

    func tabEngineDidTriggerPullToRefresh(_ tab: BrowserTabEngine) {
        // No-op: handled natively at 120Hz by ElasticScrollEngine.
    }
}

// MARK: - Native macOS 27 Tahoe Separate Tab Bar (1:1 Liquid Glass Capsule Track)

final class SeparateTabStripView: NSView, NSSpringLoadingDestination {
    static let barHeight: CGFloat = SafariMetrics.separateTabStripBarHeight
    private static let trackHeight: CGFloat = SafariMetrics.separateTabStripTrackHeight
    private static let trackHorizontalInset: CGFloat = SafariMetrics.separateTabStripHorizontalInset

    var onSelectTab: ((String) -> Void)?
    var onModifyTabSelection: ((String, NSEvent.ModifierFlags) -> Void)?
    var onCloseTab: ((String) -> Void)?
    var onReorderTabs: (([String]) -> Void)?
    var canTearOffSingleTab: (() -> Bool)?
    var onBeginTabTearOff: ((String, NSRect, NSPoint, NSPoint) -> Void)?
    var onTabHoverChanged: ((String, NSView, Bool) -> Void)?
    var onDropURL: ((URL, String?, Bool) -> Void)?
    var onTabAnimationBegan: (() -> Void)?
    var onTabAnimationEnded: (() -> Void)?

    var isTabDragActive: Bool { draggingTabID != nil || SafariTabDragCoordinator.shared.isDragging }
    var slideContentLayer: CALayer? { trackView.layer }

    func resetSlideTransform() {
        trackView.layer?.removeAnimation(forKey: "sepStripSlide")
        trackView.layer?.removeAnimation(forKey: "sepStripFade")
        trackView.layer?.transform = CATransform3DIdentity
        trackView.layer?.opacity = 1.0
    }

    private let trackView = NSView()
    private var trackGlassView: NSView?
    private let activePillSurface = NSView()
    private let activePillGlassHost = NSView()
    private var activePillGlassView: NSView?
    private let hdrHighlightView = HDRPillHighlightView()
    private var lastTrackBgColor: CGColor?

    private var slotViews: [SeparateTabSlotView] = []
    private var dividerLayers: [CALayer] = []
    private var items: [TabPresentationItem] = []
    private var lastSlotCount: Int = 0
    private var theme: AdaptiveChromeTheme = .defaultLight
    private var hoveredTabID: String?
    private(set) var isWindowFocused: Bool = true

    func setWindowFocused(_ focused: Bool) {
        guard isWindowFocused != focused else { return }
        isWindowFocused = focused
        applyAppearance(animated: false)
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

    private var draggingTabID: String?
    private var hiddenDraggedTabID: String?
    private var externalDropPlaceholder: (tabID: String, index: Int)?
    private var lastExternalPlaceholderRectInTrack: NSRect = .zero

    private var displayedItems: [TabPresentationItem] {
        guard let hiddenID = hiddenDraggedTabID else { return items }
        return items.filter { $0.id != hiddenID }
    }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.masksToBounds = true

        trackView.wantsLayer = true
        trackView.layer?.cornerRadius = Self.trackHeight * 0.5
        trackView.layer?.cornerCurve = .continuous
        trackView.layer?.masksToBounds = false
        if #available(macOS 26.0, *) {
            let tgv = NSGlassEffectView()
            tgv.style = .regular
            tgv.cornerRadius = Self.trackHeight * 0.5
            tgv.translatesAutoresizingMaskIntoConstraints = false
            tgv.isHidden = !BrowserSettings.shared.refractiveGlassToolbar
            trackView.addSubview(tgv)
            NSLayoutConstraint.activate([
                tgv.leadingAnchor.constraint(equalTo: trackView.leadingAnchor),
                tgv.trailingAnchor.constraint(equalTo: trackView.trailingAnchor),
                tgv.topAnchor.constraint(equalTo: trackView.topAnchor),
                tgv.bottomAnchor.constraint(equalTo: trackView.bottomAnchor)
            ])
            self.trackGlassView = tgv
            ToolbarGlassHDRGuard.shared.register(tgv)
        }
        addSubview(trackView)

        let pillRadius = Self.trackHeight * 0.5
        activePillSurface.wantsLayer = true
        activePillSurface.layer?.cornerRadius = pillRadius
        activePillSurface.layer?.cornerCurve = .continuous
        activePillSurface.layer?.masksToBounds = false
        activePillSurface.layer?.backgroundColor = NSColor.clear.cgColor
        if #available(macOS 26.0, *) {
            activePillSurface.layer?.preferredDynamicRange = BrowserSettings.shared.isToolbarGlassHDRDisabled ? .standard : .constrainedHigh
        }

        activePillGlassHost.translatesAutoresizingMaskIntoConstraints = false
        activePillGlassHost.wantsLayer = true
        activePillGlassHost.layer?.masksToBounds = false
        activePillSurface.addSubview(activePillGlassHost)
        NSLayoutConstraint.activate([
            activePillGlassHost.leadingAnchor.constraint(equalTo: activePillSurface.leadingAnchor),
            activePillGlassHost.trailingAnchor.constraint(equalTo: activePillSurface.trailingAnchor),
            activePillGlassHost.topAnchor.constraint(equalTo: activePillSurface.topAnchor),
            activePillGlassHost.bottomAnchor.constraint(equalTo: activePillSurface.bottomAnchor)
        ])

        if #available(macOS 26.0, *) {
            let gv = NSGlassEffectView()
            gv.style = .regular
            gv.cornerRadius = pillRadius
            gv.translatesAutoresizingMaskIntoConstraints = false
            activePillGlassHost.addSubview(gv)
            NSLayoutConstraint.activate([
                gv.leadingAnchor.constraint(equalTo: activePillGlassHost.leadingAnchor),
                gv.trailingAnchor.constraint(equalTo: activePillGlassHost.trailingAnchor),
                gv.topAnchor.constraint(equalTo: activePillGlassHost.topAnchor),
                gv.bottomAnchor.constraint(equalTo: activePillGlassHost.bottomAnchor)
            ])
            self.activePillGlassView = gv
            ToolbarGlassHDRGuard.shared.register(gv)
        }

        hdrHighlightView.translatesAutoresizingMaskIntoConstraints = false
        hdrHighlightView.cornerRadius = pillRadius
        activePillSurface.addSubview(hdrHighlightView)
        NSLayoutConstraint.activate([
            hdrHighlightView.leadingAnchor.constraint(equalTo: activePillSurface.leadingAnchor),
            hdrHighlightView.trailingAnchor.constraint(equalTo: activePillSurface.trailingAnchor),
            hdrHighlightView.topAnchor.constraint(equalTo: activePillSurface.topAnchor),
            hdrHighlightView.bottomAnchor.constraint(equalTo: activePillSurface.bottomAnchor)
        ])

        trackView.addSubview(activePillSurface)
        applyAppearance(animated: false)
        registerForDraggedTypes([.URL, .fileURL, .string, .tiff, .png])
    }

    private var springLoadTargetTabID: String?

    private func inactiveSlot(atWindowPoint loc: NSPoint) -> SeparateTabSlotView? {
        let ptInTrack = trackView.convert(loc, from: nil)
        guard let hit = slotViews.first(where: { $0.frame.contains(ptInTrack) }) else { return nil }
        let isActive = items.first(where: { $0.id == hit.tabID })?.isActive ?? false
        return isActive ? nil : hit
    }

    private func clearSpringLoadState() {
        springLoadTargetTabID = nil
        for slot in slotViews {
            slot.setSpringLoadHighlight(.none)
        }
    }

    private func updateSpringLoadTarget(for sender: NSDraggingInfo) -> NSSpringLoadingOptions {
        guard let hit = inactiveSlot(atWindowPoint: sender.draggingLocation) else {
            clearSpringLoadState()
            return []
        }
        if springLoadTargetTabID != hit.tabID {
            for slot in slotViews where slot.tabID != hit.tabID {
                slot.setSpringLoadHighlight(.none)
            }
            springLoadTargetTabID = hit.tabID
        }
        return .enabled
    }

    override func draggingEntered(_ sender: NSDraggingInfo) -> NSDragOperation {
        if SafariWindow.extractDroppedURL(from: sender.draggingPasteboard) != nil { return .copy }
        return inactiveSlot(atWindowPoint: sender.draggingLocation) != nil ? .generic : []
    }

    override func draggingUpdated(_ sender: NSDraggingInfo) -> NSDragOperation {
        if SafariWindow.extractDroppedURL(from: sender.draggingPasteboard) != nil { return .copy }
        return inactiveSlot(atWindowPoint: sender.draggingLocation) != nil ? .generic : []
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
        for slot in slotViews {
            slot.setSpringLoadHighlight(slot.tabID == targetID ? highlight : .none)
        }
    }

    func springLoadingActivated(_ activated: Bool, draggingInfo: NSDraggingInfo) {
        // Keep the native drop highlight without activating the hovered tab.
        clearSpringLoadState()
    }

    func springLoadingExited(_ draggingInfo: NSDraggingInfo) {
        clearSpringLoadState()
    }

    override func performDragOperation(_ sender: NSDraggingInfo) -> Bool {
        clearSpringLoadState()
        guard let url = SafariWindow.extractDroppedURL(from: sender.draggingPasteboard) else { return false }
        let ptInTrack = trackView.convert(sender.draggingLocation, from: nil)
        let cmdHeld = NSEvent.modifierFlags.contains(.command)
        let hitSlot = slotViews.first(where: { $0.frame.contains(ptInTrack) })
            ?? (trackView.bounds.contains(ptInTrack)
                ? slotViews.min(by: { abs($0.frame.midX - ptInTrack.x) < abs($1.frame.midX - ptInTrack.x) })
                : nil)
        onDropURL?(url, hitSlot?.tabID, cmdHeld || hitSlot == nil)
        return true
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

    func isPointInTabTrack(_ ptInWindow: NSPoint) -> Bool {
        guard !isHidden else { return false }
        let pt = trackView.convert(ptInWindow, from: nil)
        return trackView.bounds.insetBy(dx: -4, dy: -4).contains(pt)
    }

    func tabID(atWindowPoint ptInWindow: NSPoint) -> String? {
        guard !isHidden else { return nil }
        let pt = trackView.convert(ptInWindow, from: nil)
        return slotViews.first(where: { $0.frame.contains(pt) })?.tabID
    }

    func update(items newItems: [TabPresentationItem], animated: Bool = true) {
        guard draggingTabID == nil else { return }
        self.items = newItems
        rebuildSlots(animated: animated)
    }

    func apply(theme: AdaptiveChromeTheme) {
        self.theme = theme
        applyAppearance(animated: true)
        for slot in slotViews {
            slot.apply(isDark: theme.prefersLightInk)
        }
    }

    override func layout() {
        super.layout()
        guard draggingTabID == nil else { return }
        layoutTrackAndSlots(animated: false)
    }

    func setTearOffHiddenTab(id: String?, animated: Bool = true) {
        guard hiddenDraggedTabID != id else { return }
        hiddenDraggedTabID = id
        rebuildSlots(animated: animated)
    }

    func updateExternalDropPlaceholder(tabID: String, insertionIndex: Int) {
        let clamped = max(0, min(displayedItems.count, insertionIndex))
        if let existing = externalDropPlaceholder, existing.tabID == tabID && existing.index == clamped {
            return
        }
        externalDropPlaceholder = (tabID, clamped)
        layoutTrackAndSlots(animated: true)
    }

    func clearExternalTabDropPlaceholder(animated: Bool = true) {
        guard externalDropPlaceholder != nil else { return }
        externalDropPlaceholder = nil
        lastExternalPlaceholderRectInTrack = .zero
        layoutTrackAndSlots(animated: animated)
    }

    func resolvedDropSlotRectInScreen() -> NSRect? {
        guard let win = window, lastExternalPlaceholderRectInTrack.width > 10 else { return nil }
        let rectInWin = trackView.convert(lastExternalPlaceholderRectInTrack, to: nil)
        return win.convertToScreen(rectInWin)
    }

    func screenRectForTab(id: String) -> NSRect? {
        guard let win = window else { return nil }
        if let slot = slotViews.first(where: { $0.tabID == id }) {
            let rectInWin = slot.convert(slot.bounds, to: nil)
            return win.convertToScreen(rectInWin)
        }
        if let dropRect = resolvedDropSlotRectInScreen() {
            return dropRect
        }
        return nil
    }

    func dropHitTest(
        atScreenPoint screenPt: NSPoint,
        extraVerticalHysteresis: CGFloat = 0.0
    ) -> (insertionIndex: Int, slotRectInScreen: NSRect)? {
        guard !isHidden, let win = window else { return nil }
        let ptInWin = win.convertPoint(fromScreen: screenPt)
        let ptInSelf = convert(ptInWin, from: nil)
        let hitRect = NSRect(
            x: bounds.minX - 24.0,
            y: bounds.minY - (28.0 + extraVerticalHysteresis),
            width: bounds.width + 48.0,
            height: bounds.height + 52.0 + extraVerticalHysteresis * 2.0
        )
        guard hitRect.contains(ptInSelf) else { return nil }

        let visible = displayedItems
        let totalSlots = visible.count + 1
        let trackW = max(40.0, bounds.width - Self.trackHorizontalInset * 2.0)
        let slotW = trackW / CGFloat(max(1, totalSlots))
        let relX = ptInSelf.x - Self.trackHorizontalInset
        let rawIdx = Int(floor(relX / max(1.0, slotW)))
        let insertionIndex = max(0, min(visible.count, rawIdx))

        if let currentPH = externalDropPlaceholder, currentPH.index == insertionIndex, lastExternalPlaceholderRectInTrack.width > 10 {
            let rectInWin = trackView.convert(lastExternalPlaceholderRectInTrack, to: nil)
            return (insertionIndex, win.convertToScreen(rectInWin))
        }
        let trackY = floor((bounds.height - Self.trackHeight) * 0.5)
        let rectInSelf = NSRect(
            x: Self.trackHorizontalInset + CGFloat(insertionIndex) * slotW,
            y: trackY,
            width: max(40.0, slotW),
            height: Self.trackHeight
        )
        let rectInWin = convert(rectInSelf, to: nil)
        return (insertionIndex, win.convertToScreen(rectInWin))
    }

    private func handleSlotMouseDown(slot: SeparateTabSlotView, tabID: String, event: NSEvent) {
        guard let win = window else {
            onSelectTab?(tabID)
            return
        }
        let start = event.locationInWindow
        win.isMovable = false
        while let next = win.nextEvent(matching: [.leftMouseDragged, .leftMouseUp]) {
            if next.type == .leftMouseUp {
                let pt = slot.convert(next.locationInWindow, from: nil)
                if slot.bounds.contains(pt) {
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
                onTabHoverChanged?(tabID, slot, false)
                if items.count >= 2 {
                    runSeparateTabDragLoop(tabID: tabID, initialEvent: event, triggerEvent: next, draggedSlot: slot)
                    return
                }
                if items.count == 1 && canTearOffSingleTab?() == true {
                    triggerSeparateTearOff(tabID: tabID, draggedSlot: slot)
                    return
                }
                while let drain = win.nextEvent(matching: [.leftMouseDragged, .leftMouseUp]) {
                    if drain.type == .leftMouseUp { break }
                }
                return
            }
        }
    }

    private func runSeparateTabDragLoop(
        tabID: String,
        initialEvent: NSEvent,
        triggerEvent: NSEvent,
        draggedSlot: SeparateTabSlotView
    ) {
        guard let win = window, items.count >= 2 else { return }
        win.isMovable = false
        draggingTabID = tabID
        let isActive = items.first(where: { $0.id == tabID })?.isActive ?? false
        let startX = initialEvent.locationInWindow.x
        let startOriginX = draggedSlot.frame.origin.x
        let initialOrder = items.map(\.id)

        draggedSlot.layer?.zPosition = 25
        if isActive {
            activePillSurface.layer?.zPosition = 20
        } else {
            draggedSlot.isDraggingElevated = true
            trackView.addSubview(draggedSlot, positioned: .above, relativeTo: activePillSurface)
        }

        let minXBound: CGFloat = 0.0
        let maxXBound: CGFloat = max(0.0, trackView.bounds.width - draggedSlot.frame.width)
        let tearOffVertPad: CGFloat = 18.0
        let tearOffHorizPad: CGFloat = 28.0
        var toreOff = false

        func processDragEvent(_ ev: NSEvent) -> Bool {
            let ptInTrack = trackView.convert(ev.locationInWindow, from: nil)
            let outsideVert = (ptInTrack.y < -tearOffVertPad || ptInTrack.y > Self.trackHeight + tearOffVertPad)
            let outsideHoriz = (ptInTrack.x < -tearOffHorizPad || ptInTrack.x > trackView.bounds.width + tearOffHorizPad)
            if outsideVert || outsideHoriz {
                toreOff = true
                return false
            }
            let dx = ev.locationInWindow.x - startX
            let targetX = max(minXBound, min(maxXBound, startOriginX + dx))
            draggedSlot.layer?.removeAllAnimations()
            draggedSlot.frame.origin.x = targetX
            if isActive {
                activePillSurface.layer?.removeAllAnimations()
                activePillSurface.frame.origin.x = targetX
            }
            checkSeparateDragSwap(draggedId: tabID, draggedFrame: draggedSlot.frame)
            return true
        }

        if processDragEvent(triggerEvent) {
            while let next = win.nextEvent(matching: [.leftMouseDragged, .leftMouseUp]) {
                if next.type == .leftMouseUp { break }
                if !processDragEvent(next) { break }
            }
        }

        let finalOrder = items.map(\.id)
        let pillRect = win.convertToScreen(draggedSlot.convert(draggedSlot.bounds, to: nil))
        draggedSlot.isDraggingElevated = false
        draggedSlot.layer?.zPosition = 0
        activePillSurface.layer?.zPosition = 0
        draggingTabID = nil

        if toreOff {
            if finalOrder != initialOrder {
                onReorderTabs?(finalOrder)
            }
            triggerSeparateTearOff(tabID: tabID, explicitPillRectInScreen: pillRect)
            return
        }

        layoutTrackAndSlots(animated: true)
        if finalOrder != initialOrder {
            onReorderTabs?(finalOrder)
        }
    }

    private func checkSeparateDragSwap(draggedId: String, draggedFrame: NSRect) {
        guard let fromIdx = items.firstIndex(where: { $0.id == draggedId }) else { return }
        let draggedPinned = items[fromIdx].isPinned
        var targetIdx: Int? = nil
        if fromIdx > 0 {
            for idx in stride(from: fromIdx - 1, through: 0, by: -1) {
                let other = items[idx]
                guard other.isPinned == draggedPinned, idx < slotViews.count else { continue }
                if draggedFrame.minX < slotViews[idx].frame.midX - 2.0 {
                    targetIdx = idx
                } else {
                    break
                }
            }
        }
        if targetIdx == nil && fromIdx + 1 < items.count {
            for idx in (fromIdx + 1)..<items.count {
                let other = items[idx]
                guard other.isPinned == draggedPinned, idx < slotViews.count else { continue }
                if draggedFrame.maxX > slotViews[idx].frame.midX + 2.0 {
                    targetIdx = idx
                } else {
                    break
                }
            }
        }
        guard let newIdx = targetIdx, newIdx != fromIdx else { return }
        let moved = items.remove(at: fromIdx)
        items.insert(moved, at: newIdx)
        let movedSlot = slotViews.remove(at: fromIdx)
        slotViews.insert(movedSlot, at: newIdx)
        layoutTrackAndSlots(animated: true)
    }

    private func triggerSeparateTearOff(tabID: String, draggedSlot: SeparateTabSlotView? = nil, explicitPillRectInScreen: NSRect? = nil) {
        let pillRect: NSRect
        if let explicitPillRectInScreen {
            pillRect = explicitPillRectInScreen
        } else if let draggedSlot, let win = window {
            pillRect = win.convertToScreen(draggedSlot.convert(draggedSlot.bounds, to: nil))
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

    private func rebuildSlots(animated: Bool) {
        var existingByID: [String: SeparateTabSlotView] = [:]
        for v in slotViews { existingByID[v.tabID] = v }

        let visible = displayedItems
        let validIDs = Set(visible.map(\.id))
        let nextActiveItem = visible.first(where: \.isActive)
        let nextActiveOldFrame = nextActiveItem.flatMap { existingByID[$0.id]?.frame }
        let shouldAnimateClose = animated && (window?.isVisible == true) && !(window?.inLiveResize ?? true) && lastSlotCount > 0
        var activeTabWasClosed = false
        for (id, view) in existingByID where !validIDs.contains(id) {
            let closedWasActive = abs(view.frame.midX - activePillSurface.frame.midX) < max(4.0, view.frame.width * 0.25)
                && activePillSurface.frame.width > 1
            if closedWasActive { activeTabWasClosed = true }
            if shouldAnimateClose && id != draggingTabID && view.frame.width > 1 {
                let closedRightOfNextActive = (nextActiveOldFrame != nil) ? (view.frame.midX > nextActiveOldFrame!.midX) : false
                let collapseX = closedRightOfNextActive ? view.frame.maxX : view.frame.minX
                let collapseFrame = NSRect(x: collapseX, y: view.frame.minY, width: 0, height: view.frame.height)
                view.wantsLayer = true
                // Collapse the real transparent slot directly over the live glass track (never paint an opaque pill ghost).
                if let vLayer = view.layer {
                    let fade = CABasicAnimation(keyPath: "opacity")
                    fade.preferFullRefreshRate()
                    fade.fromValue = Float(view.alphaValue)
                    fade.toValue = 0.0
                    fade.duration = 0.105
                    fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
                    fade.fillMode = .forwards
                    fade.isRemovedOnCompletion = false
                    vLayer.opacity = 0.0
                    vLayer.add(fade, forKey: "sepSlotCloseFade")
                }
                NSAnimationContext.runAnimationGroup({ ctx in
                    ctx.duration = MotionPreference.reduced ? 0.0 : SafariMetrics.tabReflowDuration
                    ctx.timingFunction = SafariMetrics.tabReflowTimingFunction()
                    view.animator().frame = collapseFrame
                    view.animator().alphaValue = 0.0
                }, completionHandler: {
                    view.removeFromSuperview()
                })
            } else {
                view.removeFromSuperview()
            }
        }
        if activeTabWasClosed, shouldAnimateClose, let oldNextFrame = nextActiveOldFrame, oldNextFrame.width > 1 {
            // Flush activePillSurface to the newly active tab's existing slot BEFORE animating layoutSlots
            // so it grows out of THAT tab rather than sliding across from the closing tab.
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            activePillSurface.layer?.removeAllAnimations()
            activePillSurface.frame = oldNextFrame
            CATransaction.commit()
            CATransaction.flush()
        }

        var nextSlots: [SeparateTabSlotView] = []
        for item in visible {
            let slot: SeparateTabSlotView
            if let reused = existingByID[item.id] {
                slot = reused
            } else {
                slot = SeparateTabSlotView(tabID: item.id)
                slot.onSelect = { [weak self] id in self?.onSelectTab?(id) }
                slot.onClose = { [weak self] id in self?.onCloseTab?(id) }
                slot.onMouseDownTrack = { [weak self, weak slot] event in
                    guard let self, let slot else { return }
                    self.handleSlotMouseDown(slot: slot, tabID: slot.tabID, event: event)
                }
                slot.onHoverChanged = { [weak self, weak slot] id, hovered in
                    guard let self else { return }
                    self.hoveredTabID = hovered ? id : (self.hoveredTabID == id ? nil : self.hoveredTabID)
                    self.updateDividersVisibility()
                    if let slot {
                        self.onTabHoverChanged?(id, slot, hovered)
                    }
                }
                trackView.addSubview(slot, positioned: .above, relativeTo: activePillSurface)
            }
            slot.configure(item: item, isDark: theme.prefersLightInk)
            nextSlots.append(slot)
        }
        slotViews = nextSlots

        let neededDividers = max(0, visible.count - 1)
        while dividerLayers.count < neededDividers {
            let l = CALayer()
            trackView.layer?.insertSublayer(l, below: activePillSurface.layer)
            dividerLayers.append(l)
        }
        while dividerLayers.count > neededDividers {
            dividerLayers.removeLast().removeFromSuperlayer()
        }

        layoutTrackAndSlots(animated: animated)
        applyAppearance(animated: false)
    }

    private func layoutTrackAndSlots(animated: Bool) {
        let trackW = max(40.0, bounds.width - Self.trackHorizontalInset * 2.0)
        // Exact macOS 27.3 Safari (`separate_3tabs_1200`): `32 pt` track flush below `52 pt` toolbar (`6 pt` bottom breathing room).
        let trackY = max(0.0, bounds.height - Self.trackHeight)
        trackView.frame = NSRect(x: Self.trackHorizontalInset, y: trackY, width: trackW, height: Self.trackHeight)

        lastExternalPlaceholderRectInTrack = .zero
        let visible = displayedItems
        let phIndex: Int? = externalDropPlaceholder.map { max(0, min(visible.count, $0.index)) }
        let totalSlots = visible.count + (phIndex != nil ? 1 : 0)
        guard totalSlots > 0 else {
            activePillSurface.isHidden = true
            return
        }

        let slotW = trackW / CGFloat(totalSlots)
        let activeVisualIdx = visible.firstIndex(where: \.isActive)
        let activeSlotPos: Int?
        if let aIdx = activeVisualIdx {
            if let ph = phIndex, ph <= aIdx {
                activeSlotPos = aIdx + 1
            } else {
                activeSlotPos = aIdx
            }
        } else {
            activeSlotPos = nil
        }

        let prevSlotCount = lastSlotCount
        let structureChanged = (prevSlotCount != 0 && prevSlotCount != totalSlots) || draggingTabID != nil || phIndex != nil
        let stripDuration: TimeInterval = MotionPreference.reduced ? 0.0 : SafariMetrics.tabReflowDuration
        let stripCurve = SafariMetrics.tabReflowTimingFunction()
        lastSlotCount = totalSlots

        let canAnimate = animated && !MotionPreference.reduced && !isHidden && (window?.isVisible == true) && !(window?.inLiveResize ?? true)
        var animatedFrames: [(NSView, NSRect)] = []
        if let aPos = activeSlotPos {
            activePillSurface.isHidden = false
            let targetPillFrame = NSRect(x: CGFloat(aPos) * slotW, y: 0.0, width: slotW, height: Self.trackHeight)
            let activeID = visible[activeVisualIdx!].id
            if draggingTabID != activeID {
                if canAnimate && structureChanged && activePillSurface.frame.width > 1 {
                    animatedFrames.append((activePillSurface, targetPillFrame))
                } else {
                    activePillSurface.frame = targetPillFrame
                }
            }
        } else {
            activePillSurface.isHidden = true
        }

        if let ph = phIndex {
            lastExternalPlaceholderRectInTrack = NSRect(x: CGFloat(ph) * slotW, y: 0.0, width: slotW, height: Self.trackHeight)
        }

        for (idx, slot) in slotViews.enumerated() {
            let visualPos = (phIndex != nil && idx >= phIndex!) ? (idx + 1) : idx
            let targetFrame = NSRect(x: CGFloat(visualPos) * slotW, y: 0.0, width: slotW, height: Self.trackHeight)
            if draggingTabID != slot.tabID {
                if canAnimate && structureChanged {
                    if slot.frame.width <= 1 {
                        slot.frame = NSRect(x: targetFrame.minX, y: 0.0, width: 0.0, height: Self.trackHeight)
                        slot.alphaValue = 0.0
                    }
                    animatedFrames.append((slot, targetFrame))
                } else {
                    slot.frame = targetFrame
                    slot.alphaValue = 1.0
                }
            }
        }

        if !animatedFrames.isEmpty {
            onTabAnimationBegan?()
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = stripDuration
                ctx.timingFunction = stripCurve
                ctx.allowsImplicitAnimation = true
                for (v, f) in animatedFrames {
                    v.animator().frame = f
                    v.animator().alphaValue = 1.0
                }
                activePillSurface.layoutSubtreeIfNeeded()
            }, completionHandler: { [weak self] in
                self?.onTabAnimationEnded?()
            })
        }

        CATransaction.begin()
        let animateDividers = canAnimate && structureChanged && !animatedFrames.isEmpty
        CATransaction.setDisableActions(!animateDividers)
        if animateDividers {
            CATransaction.setAnimationDuration(stripDuration)
            CATransaction.setAnimationTimingFunction(stripCurve)
        }
        let divH: CGFloat = 14.0
        let divY = floor((Self.trackHeight - divH) * 0.5)
        for (i, div) in dividerLayers.enumerated() {
            let pos = (phIndex != nil && i >= phIndex!) ? (i + 1) : i
            let x = round(CGFloat(pos + 1) * slotW)
            div.frame = CGRect(x: x, y: divY, width: 1.0, height: divH)
        }
        CATransaction.commit()
        updateDividersVisibility()
    }

    private func updateDividersVisibility() {
        let visible = displayedItems
        let activeIdx = visible.firstIndex(where: \.isActive) ?? -1
        let hoverIdx = hoveredTabID.flatMap { hid in visible.firstIndex(where: { $0.id == hid }) } ?? -1
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        for (i, div) in dividerLayers.enumerated() {
            let touchesActive = (i == activeIdx) || (i + 1 == activeIdx)
            let touchesHover = (i == hoverIdx) || (i + 1 == hoverIdx)
            div.isHidden = touchesActive || touchesHover
        }
        CATransaction.commit()
    }

    private func applyAppearance(animated: Bool) {
        let isDark = theme.prefersLightInk
        let useGlassTrack = BrowserSettings.shared.refractiveGlassToolbar
        let hdrDisabled = BrowserSettings.shared.isToolbarGlassHDRDisabled
        if #available(macOS 26.0, *), let tgv = trackGlassView as? NSGlassEffectView {
            tgv.isHidden = !useGlassTrack
            if useGlassTrack {
                tgv.style = .regular
                tgv.appearance = theme.preferredAppearance
                if hdrDisabled {
                    tgv.tintColor = isDark
                        ? NSColor(srgbRed: 0.24, green: 0.24, blue: 0.27, alpha: 0.36)
                        : NSColor.black.withAlphaComponent(0.085)
                } else {
                    tgv.tintColor = isDark
                        ? NSColor.black.withAlphaComponent(0.22)
                        : NSColor.black.withAlphaComponent(0.06)
                }
            }
        }
        let targetTrackCg: CGColor = {
            if useGlassTrack {
                if hdrDisabled {
                    return (isDark
                        ? NSColor.white.withAlphaComponent(0.06)
                        : NSColor.black.withAlphaComponent(0.035)).cgColor
                }
                return NSColor.clear.cgColor
            }
            if !isWindowFocused && !isDark {
                return NSColor.black.withAlphaComponent(0.095).cgColor
            }
            return theme.tabTrackBackgroundColor.cgColor
        }()
        if lastTrackBgColor != targetTrackCg {
            if animated, !useGlassTrack, let prev = lastTrackBgColor, let layer = trackView.layer {
                let anim = CABasicAnimation(keyPath: "backgroundColor")
                anim.preferFullRefreshRate()
                anim.fromValue = prev
                anim.toValue = targetTrackCg
                anim.duration = 0.22
                anim.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                layer.add(anim, forKey: "sepTrackBgFade")
            }
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            trackView.layer?.backgroundColor = targetTrackCg
            CATransaction.commit()
            lastTrackBgColor = targetTrackCg
        }
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        if useGlassTrack && hdrDisabled {
            trackView.layer?.borderWidth = 0.5
            trackView.layer?.borderColor = (isDark
                ? NSColor.white.withAlphaComponent(0.16)
                : NSColor.black.withAlphaComponent(0.12)).cgColor
        } else {
            trackView.layer?.borderWidth = 0.0
            trackView.layer?.borderColor = nil
        }
        CATransaction.commit()

        let screen = window?.screen ?? NSScreen.main
        let exposure = SafariMetrics.activeTabLinearExposure(for: screen)
        let fill = theme.activeTabFillColor.usingColorSpace(.sRGB) ?? theme.activeTabFillColor

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        if #available(macOS 26.0, *), let gv = activePillGlassView as? NSGlassEffectView {
            let pillRange: CALayer.DynamicRange = (isDark || hdrDisabled) ? .standard : .constrainedHigh
            HDRColorFactory.applyToolbarGlassHDRPolicy(disabled: hdrDisabled, recursivelyTo: gv.layer)
            HDRColorFactory.applyToolbarGlassHDRPolicy(disabled: hdrDisabled, recursivelyTo: trackGlassView?.layer)
            activePillSurface.layer?.preferredDynamicRange = pillRange
            gv.layer?.preferredDynamicRange = pillRange
            gv.appearance = theme.preferredAppearance
            gv.cornerRadius = Self.trackHeight * 0.5
            activePillGlassHost.isHidden = false
            if !isWindowFocused {
                // Pure translucent white lift over the track (never opaque), matching real macOS 27 Safari unfocused pill.
                activePillGlassHost.isHidden = true
                gv.tintColor = nil
                activePillSurface.layer?.backgroundColor = (isDark
                    ? NSColor.white.withAlphaComponent(0.14)
                    : NSColor.white.withAlphaComponent(0.42)).cgColor
                activePillSurface.layer?.borderWidth = 0.5
                activePillSurface.layer?.borderColor = (isDark
                    ? NSColor.white.withAlphaComponent(0.22)
                    : NSColor.black.withAlphaComponent(0.155)).cgColor
                activePillSurface.layer?.shadowOpacity = 0.0
            } else if isDark {
                if hdrDisabled {
                    let r = min(1.0, fill.redComponent * 0.45 + 0.22)
                    let g = min(1.0, fill.greenComponent * 0.45 + 0.22)
                    let b = min(1.0, fill.blueComponent * 0.45 + 0.25)
                    gv.tintColor = NSColor(srgbRed: r, green: g, blue: b, alpha: 0.46)
                    activePillSurface.layer?.backgroundColor = NSColor.white.withAlphaComponent(0.14).cgColor
                    activePillSurface.layer?.borderWidth = 0.5
                    activePillSurface.layer?.borderColor = NSColor.white.withAlphaComponent(0.24).cgColor
                    activePillSurface.layer?.shadowColor = NSColor.black.cgColor
                    activePillSurface.layer?.shadowOpacity = 0.28
                    activePillSurface.layer?.shadowRadius = 3.0
                    activePillSurface.layer?.shadowOffset = CGSize(width: 0, height: -1)
                    if activePillSurface.bounds.width > 1, activePillSurface.bounds.height > 1 {
                        let r = activePillSurface.bounds.height * 0.5
                        activePillSurface.layer?.shadowPath = CGPath(roundedRect: activePillSurface.bounds, cornerWidth: r, cornerHeight: r, transform: nil)
                    }
                } else {
                    gv.tintColor = NSColor(
                        srgbRed: fill.redComponent,
                        green: fill.greenComponent,
                        blue: fill.blueComponent,
                        alpha: 0.12
                    )
                    activePillSurface.layer?.backgroundColor = NSColor.clear.cgColor
                    activePillSurface.layer?.borderWidth = 0.5
                    activePillSurface.layer?.borderColor = NSColor.white.withAlphaComponent(0.14).cgColor
                    activePillSurface.layer?.shadowOpacity = 0.0
                }
            } else if hdrDisabled {
                activePillGlassHost.isHidden = false
                gv.tintColor = NSColor(
                    srgbRed: fill.redComponent,
                    green: fill.greenComponent,
                    blue: fill.blueComponent,
                    alpha: 0.92
                )
                activePillSurface.layer?.backgroundColor = NSColor(
                    srgbRed: fill.redComponent,
                    green: fill.greenComponent,
                    blue: fill.blueComponent,
                    alpha: 0.88
                ).cgColor
                activePillSurface.layer?.borderWidth = 0.5
                activePillSurface.layer?.borderColor = NSColor.black.withAlphaComponent(0.16).cgColor
                activePillSurface.layer?.shadowOpacity = 0.0
            } else {
                activePillGlassHost.isHidden = false
                gv.tintColor = NSColor(
                    red: fill.redComponent,
                    green: fill.greenComponent,
                    blue: fill.blueComponent,
                    alpha: 0.42,
                    linearExposure: exposure
                )
                activePillSurface.layer?.backgroundColor = NSColor.clear.cgColor
                activePillSurface.layer?.borderWidth = 0.0
                activePillSurface.layer?.shadowOpacity = 0.0
            }
        } else {
            activePillSurface.layer?.backgroundColor = fill.withAlphaComponent(0.92).cgColor
            activePillSurface.layer?.borderWidth = 0.5
            activePillSurface.layer?.borderColor = (isDark ? NSColor.white.withAlphaComponent(0.16) : NSColor.black.withAlphaComponent(0.08)).cgColor
        }
        hdrHighlightView.isLightInkOnDark = isDark
        hdrHighlightView.accentTintColor = theme.sampledColor
        hdrHighlightView.updateHDRColors()

        let divColor = (isDark
            ? NSColor.white.withAlphaComponent(0.16)
            : NSColor.black.withAlphaComponent(0.12)).cgColor
        for div in dividerLayers {
            div.backgroundColor = divColor
        }
        CATransaction.commit()
    }
}

private final class SeparateTabSlotView: NSView {
    let tabID: String
    var onSelect: ((String) -> Void)?
    var onClose: ((String) -> Void)?
    var onMouseDownTrack: ((NSEvent) -> Void)?
    var onHoverChanged: ((String, Bool) -> Void)?
    var isDraggingElevated: Bool = false {
        didSet {
            guard oldValue != isDraggingElevated else { return }
            updateHoverVisuals(animated: false)
        }
    }
    override var mouseDownCanMoveWindow: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    private let hoverFillView = NSView()
    private let centerStack = NSStackView()
    private let faviconView = NSImageView()
    private let titleLabel = NSTextField(labelWithString: "")
    private let closePlateView = NSView()
    private let closeGlyphView = NSImageView()
    private var tracking: NSTrackingArea?
    private var isHovered = false
    private var isCloseHovered = false
    private var isSelected = false
    private var springLoadHighlight: NSSpringLoadingHighlight = .none
    private var isActive = false
    private var isDark = false
    private var hasCustomFavicon = false

    func setSpringLoadHighlight(_ highlight: NSSpringLoadingHighlight) {
        guard springLoadHighlight != highlight else { return }
        springLoadHighlight = highlight
        updateHoverVisuals(animated: false)
    }

    private var closeHitRect: NSRect {
        let s: CGFloat = 18.0
        return NSRect(x: 6.0, y: floor((bounds.height - s) * 0.5), width: s, height: s)
    }

    init(tabID: String) {
        self.tabID = tabID
        super.init(frame: .zero)
        wantsLayer = true

        hoverFillView.wantsLayer = true
        hoverFillView.layer?.cornerRadius = 14.0
        hoverFillView.layer?.cornerCurve = .continuous
        hoverFillView.alphaValue = 0.0
        addSubview(hoverFillView)

        closePlateView.wantsLayer = true
        closePlateView.layer?.cornerRadius = 9.0
        closePlateView.layer?.cornerCurve = .continuous
        closePlateView.alphaValue = 0.0
        addSubview(closePlateView)

        closeGlyphView.imageScaling = .scaleNone
        closeGlyphView.image = NSImage(systemSymbolName: "xmark", accessibilityDescription: "Close Tab")?
            .withSymbolConfiguration(.init(pointSize: 9.5, weight: .semibold))
        closeGlyphView.alphaValue = 0.0
        addSubview(closeGlyphView)

        faviconView.translatesAutoresizingMaskIntoConstraints = false
        faviconView.imageScaling = .scaleProportionallyDown
        NSLayoutConstraint.activate([
            faviconView.widthAnchor.constraint(equalToConstant: 14),
            faviconView.heightAnchor.constraint(equalToConstant: 14)
        ])

        titleLabel.translatesAutoresizingMaskIntoConstraints = false
        titleLabel.font = NSFont.systemFont(ofSize: 12.5, weight: .regular)
        titleLabel.lineBreakMode = .byTruncatingTail
        titleLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)

        centerStack.orientation = .horizontal
        centerStack.alignment = .centerY
        centerStack.spacing = 6.0
        centerStack.translatesAutoresizingMaskIntoConstraints = false
        centerStack.addArrangedSubview(faviconView)
        centerStack.addArrangedSubview(titleLabel)
        addSubview(centerStack)

        NSLayoutConstraint.activate([
            centerStack.centerXAnchor.constraint(equalTo: centerXAnchor),
            centerStack.centerYAnchor.constraint(equalTo: centerYAnchor),
            centerStack.leadingAnchor.constraint(greaterThanOrEqualTo: leadingAnchor, constant: 28),
            centerStack.trailingAnchor.constraint(lessThanOrEqualTo: trailingAnchor, constant: -14)
        ])
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

    override func layout() {
        super.layout()
        hoverFillView.frame = bounds
        hoverFillView.layer?.cornerRadius = bounds.height * 0.5
        let cr = closeHitRect
        closePlateView.frame = cr
        closeGlyphView.frame = cr
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let tracking { removeTrackingArea(tracking) }
        let ta = NSTrackingArea(
            rect: bounds,
            options: [.mouseEnteredAndExited, .mouseMoved, .activeAlways, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(ta)
        tracking = ta
    }

    func configure(item: TabPresentationItem, isDark: Bool) {
        self.isActive = item.isActive
        self.isSelected = item.isSelected
        self.isDark = isDark
        let isStart = (item.url == nil || item.url?.scheme == "safarium")
        let text = isStart ? "Start Page" : (item.title.isEmpty ? URLInputNormalizer.displayDomain(for: item.url) : item.title)
        titleLabel.stringValue = text
        titleLabel.font = NSFont.systemFont(ofSize: 12.5, weight: item.isActive ? .medium : .regular)

        if let fav = item.favicon, !isStart {
            hasCustomFavicon = true
            faviconView.image = fav
            faviconView.contentTintColor = nil
        } else {
            hasCustomFavicon = false
            faviconView.image = NSImage(
                systemSymbolName: isStart ? "star" : "globe",
                accessibilityDescription: nil
            )?.withSymbolConfiguration(.init(pointSize: 12.0, weight: .regular))
        }
        apply(isDark: isDark)
    }

    func apply(isDark: Bool) {
        self.isDark = isDark
        let primary = isDark ? NSColor.white.withAlphaComponent(0.95) : NSColor.black.withAlphaComponent(0.88)
        let secondary = isDark ? NSColor.white.withAlphaComponent(0.68) : NSColor.black.withAlphaComponent(0.60)
        titleLabel.textColor = isActive ? primary : secondary
        if !hasCustomFavicon {
            faviconView.contentTintColor = isActive ? primary.withAlphaComponent(0.75) : secondary.withAlphaComponent(0.75)
        }
        let hoverAlpha: CGFloat = isActive ? (isDark ? 0.04 : 0.025) : (isDark ? 0.08 : 0.048)
        hoverFillView.layer?.backgroundColor = (isDark
            ? NSColor.white.withAlphaComponent(hoverAlpha)
            : NSColor.black.withAlphaComponent(hoverAlpha)).cgColor
        closePlateView.layer?.backgroundColor = (isDark
            ? NSColor.white.withAlphaComponent(0.14)
            : NSColor.black.withAlphaComponent(0.085)).cgColor
        updateHoverVisuals(animated: false)
    }

    override func mouseEntered(with event: NSEvent) {
        isHovered = true
        updateCloseHover(event)
        onHoverChanged?(tabID, true)
        updateHoverVisuals(animated: true)
    }

    override func mouseMoved(with event: NSEvent) {
        let prev = isCloseHovered
        updateCloseHover(event)
        if prev != isCloseHovered {
            updateHoverVisuals(animated: true)
        }
    }

    override func mouseExited(with event: NSEvent) {
        isHovered = false
        isCloseHovered = false
        onHoverChanged?(tabID, false)
        updateHoverVisuals(animated: true)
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
        let wasHovered = isHovered || isCloseHovered
        isHovered = false
        isCloseHovered = false
        if wasHovered {
            onHoverChanged?(tabID, false)
            updateHoverVisuals(animated: false)
        }
    }

    private func updateCloseHover(_ event: NSEvent) {
        let pt = convert(event.locationInWindow, from: nil)
        isCloseHovered = isHovered && closeHitRect.insetBy(dx: -2, dy: -2).contains(pt)
    }

    override func mouseDown(with event: NSEvent) {
        let pt = convert(event.locationInWindow, from: nil)
        if isHovered && closeHitRect.insetBy(dx: -2, dy: -2).contains(pt) {
            clearHoverOnDetach()
            onClose?(tabID)
            return
        }
        if let onMouseDownTrack {
            onMouseDownTrack(event)
        } else {
            clearHoverOnDetach()
            onSelect?(tabID)
        }
    }

    override func otherMouseDown(with event: NSEvent) {
        if event.buttonNumber == 2 {
            clearHoverOnDetach()
            onClose?(tabID)
        } else {
            super.otherMouseDown(with: event)
        }
    }

    private func updateHoverVisuals(animated: Bool) {
        let glyphColor: NSColor
        if isCloseHovered {
            glyphColor = isDark ? NSColor.white.withAlphaComponent(0.94) : NSColor.black.withAlphaComponent(0.84)
        } else {
            glyphColor = isDark ? NSColor.white.withAlphaComponent(0.56) : NSColor.black.withAlphaComponent(0.46)
        }
        closeGlyphView.contentTintColor = glyphColor

        if isDraggingElevated {
            hoverFillView.layer?.backgroundColor = (isDark
                ? NSColor.white.withAlphaComponent(0.16)
                : NSColor.white.withAlphaComponent(0.88)).cgColor
            hoverFillView.layer?.borderWidth = 0.0
        } else if springLoadHighlight == .emphasized {
            hoverFillView.layer?.backgroundColor = (isDark
                ? NSColor.white.withAlphaComponent(0.16)
                : NSColor.black.withAlphaComponent(0.12)).cgColor
            hoverFillView.layer?.borderWidth = 0.0
        } else if isSelected {
            hoverFillView.layer?.backgroundColor = NSColor.controlAccentColor.withAlphaComponent(isDark ? 0.28 : 0.16).cgColor
            hoverFillView.layer?.borderWidth = 1.0
            hoverFillView.layer?.borderColor = NSColor.controlAccentColor.withAlphaComponent(isDark ? 0.68 : 0.52).cgColor
        } else {
            hoverFillView.layer?.backgroundColor = (isDark
                ? NSColor.white.withAlphaComponent(0.08)
                : NSColor.black.withAlphaComponent(0.055)).cgColor
            hoverFillView.layer?.borderWidth = 0.0
        }

        let applyState = {
            self.hoverFillView.alphaValue = (self.isSelected || self.isHovered || self.isDraggingElevated || self.springLoadHighlight != .none) ? 1.0 : 0.0
            self.closeGlyphView.alphaValue = (self.isHovered && !self.isDraggingElevated) ? 1.0 : 0.0
            self.closePlateView.alphaValue = (self.isCloseHovered && !self.isDraggingElevated) ? 1.0 : 0.0
        }
        if animated {
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.12
                ctx.allowsImplicitAnimation = true
                applyState()
            }
        } else {
            applyState()
        }
    }
}

// MARK: - Native macOS 27 Tahoe Vertical Tab Icon Rail + Interactive Floating Glass Hover Pill

final class VerticalTabRailView: NSView, NSSpringLoadingDestination {
    static let railWidth: CGFloat = SafariMetrics.verticalTabRailWidth

    var onSelectTab: ((String) -> Void)?
    var onModifyTabSelection: ((String, NSEvent.ModifierFlags) -> Void)?
    var onCloseTab: ((String) -> Void)?
    var onReorderTabs: (([String]) -> Void)?
    var canTearOffSingleTab: (() -> Bool)?
    var onBeginTabTearOff: ((String, NSRect, NSPoint, NSPoint) -> Void)?
    var onTabHoverChanged: ((String, NSView, Bool) -> Void)?
    var onDropURL: ((URL, String?, Bool) -> Void)?

    var isTabDragActive: Bool { draggingTabID != nil || SafariTabDragCoordinator.shared.isDragging }

    private let scrollView = NSScrollView()
    private let capsuleHostView = NSView()
    private var capsuleGlassView: NSView?
    private let stackView = NSStackView()
    private let trailingHairline = NSView()
    private var rowViews: [VerticalTabIconRowView] = []
    private var items: [TabPresentationItem] = []
    private var theme: AdaptiveChromeTheme = .defaultLight
    private var hoverPopoverPanel: NSPanel?
    private var hoveredTabID: String?
    private var activePillTabID: String?
    private var isPointerInPill: Bool = false
    private var dismissWorkItem: DispatchWorkItem?

    private var draggingTabID: String?
    private var hiddenDraggedTabID: String?
    private var externalDropPlaceholder: (tabID: String, index: Int)?
    private var placeholderSpacerView: NSView?

    private var displayedItems: [TabPresentationItem] {
        guard let hiddenID = hiddenDraggedTabID else { return items }
        return items.filter { $0.id != hiddenID }
    }

    private var springLoadTargetTabID: String?

    private func inactiveRow(atWindowPoint loc: NSPoint) -> VerticalTabIconRowView? {
        rowViews.first { row in
            guard !row.currentItem.isActive else { return false }
            let pt = row.convert(loc, from: nil)
            return row.bounds.contains(pt)
        }
    }

    private func clearSpringLoadState() {
        springLoadTargetTabID = nil
        for row in rowViews {
            row.setSpringLoadHighlight(.none)
        }
    }

    private func updateSpringLoadTarget(for sender: NSDraggingInfo) -> NSSpringLoadingOptions {
        guard let hit = inactiveRow(atWindowPoint: sender.draggingLocation) else {
            clearSpringLoadState()
            return []
        }
        if springLoadTargetTabID != hit.tabID {
            for row in rowViews where row.tabID != hit.tabID {
                row.setSpringLoadHighlight(.none)
            }
            springLoadTargetTabID = hit.tabID
        }
        return .enabled
    }

    override func draggingEntered(_ sender: NSDraggingInfo) -> NSDragOperation {
        if SafariWindow.extractDroppedURL(from: sender.draggingPasteboard) != nil { return .copy }
        return inactiveRow(atWindowPoint: sender.draggingLocation) != nil ? .generic : []
    }

    override func draggingUpdated(_ sender: NSDraggingInfo) -> NSDragOperation {
        if SafariWindow.extractDroppedURL(from: sender.draggingPasteboard) != nil { return .copy }
        return inactiveRow(atWindowPoint: sender.draggingLocation) != nil ? .generic : []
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
        for row in rowViews {
            row.setSpringLoadHighlight(row.tabID == targetID ? highlight : .none)
        }
    }

    func springLoadingActivated(_ activated: Bool, draggingInfo: NSDraggingInfo) {
        // Keep the native drop highlight without activating the hovered tab.
        clearSpringLoadState()
    }

    func springLoadingExited(_ draggingInfo: NSDraggingInfo) {
        clearSpringLoadState()
    }

    override func performDragOperation(_ sender: NSDraggingInfo) -> Bool {
        clearSpringLoadState()
        guard let url = SafariWindow.extractDroppedURL(from: sender.draggingPasteboard) else { return false }
        let cmdHeld = NSEvent.modifierFlags.contains(.command)
        let hitRow = rowViews.first(where: { row in
            let pt = row.convert(sender.draggingLocation, from: nil)
            return row.bounds.contains(pt)
        })
        onDropURL?(url, hitRow?.tabID, cmdHeld || hitRow == nil)
        return true
    }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        registerForDraggedTypes([.URL, .fileURL, .string, .tiff, .png])

        scrollView.translatesAutoresizingMaskIntoConstraints = false
        scrollView.drawsBackground = false
        scrollView.hasVerticalScroller = false
        scrollView.borderType = .noBorder

        let clip = VerticalFlippedClipView()
        clip.drawsBackground = false
        scrollView.contentView = clip

        let doc = VerticalFlippedView()
        doc.translatesAutoresizingMaskIntoConstraints = false

        // Floating 36pt-wide Liquid Glass pill capsule hugging the vertical tab icons (matches top toolbar capsules 1:1)
        capsuleHostView.translatesAutoresizingMaskIntoConstraints = false
        capsuleHostView.wantsLayer = true
        capsuleHostView.layer?.cornerRadius = 18.0
        capsuleHostView.layer?.cornerCurve = .continuous
        capsuleHostView.layer?.masksToBounds = false
        if #available(macOS 26.0, *) {
            let gv = NSGlassEffectView()
            gv.style = .regular
            gv.cornerRadius = 18.0
            gv.translatesAutoresizingMaskIntoConstraints = false
            capsuleHostView.addSubview(gv)
            NSLayoutConstraint.activate([
                gv.leadingAnchor.constraint(equalTo: capsuleHostView.leadingAnchor),
                gv.trailingAnchor.constraint(equalTo: capsuleHostView.trailingAnchor),
                gv.topAnchor.constraint(equalTo: capsuleHostView.topAnchor),
                gv.bottomAnchor.constraint(equalTo: capsuleHostView.bottomAnchor)
            ])
            self.capsuleGlassView = gv
            ToolbarGlassHDRGuard.shared.register(gv)
        }

        stackView.orientation = .vertical
        stackView.alignment = .centerX
        stackView.spacing = 4.0
        stackView.edgeInsets = NSEdgeInsets(top: 4, left: 0, bottom: 4, right: 0)
        stackView.translatesAutoresizingMaskIntoConstraints = false
        capsuleHostView.addSubview(stackView)
        doc.addSubview(capsuleHostView)
        scrollView.documentView = doc
        addSubview(scrollView)

        trailingHairline.translatesAutoresizingMaskIntoConstraints = false
        trailingHairline.wantsLayer = true
        trailingHairline.isHidden = true
        addSubview(trailingHairline)

        NSLayoutConstraint.activate([
            scrollView.leadingAnchor.constraint(equalTo: leadingAnchor),
            {
                let c = scrollView.trailingAnchor.constraint(equalTo: trailingAnchor)
                c.priority = .init(999)  // the rail collapses to width 0; give way quietly instead of an unsatisfiable-constraint break
                return c
            }(),
            scrollView.topAnchor.constraint(equalTo: topAnchor, constant: SafariMetrics.toolbarHeight),
            scrollView.bottomAnchor.constraint(equalTo: bottomAnchor),

            doc.leadingAnchor.constraint(equalTo: clip.leadingAnchor),
            doc.trailingAnchor.constraint(equalTo: clip.trailingAnchor),
            doc.topAnchor.constraint(equalTo: clip.topAnchor),
            doc.widthAnchor.constraint(equalTo: clip.widthAnchor),

            capsuleHostView.centerXAnchor.constraint(equalTo: doc.centerXAnchor),
            capsuleHostView.widthAnchor.constraint(equalToConstant: 36),
            capsuleHostView.topAnchor.constraint(equalTo: doc.topAnchor, constant: 6),
            capsuleHostView.bottomAnchor.constraint(equalTo: doc.bottomAnchor, constant: -10),

            stackView.leadingAnchor.constraint(equalTo: capsuleHostView.leadingAnchor),
            stackView.trailingAnchor.constraint(equalTo: capsuleHostView.trailingAnchor),
            stackView.topAnchor.constraint(equalTo: capsuleHostView.topAnchor),
            stackView.bottomAnchor.constraint(equalTo: capsuleHostView.bottomAnchor),

            trailingHairline.trailingAnchor.constraint(equalTo: trailingAnchor),
            trailingHairline.topAnchor.constraint(equalTo: topAnchor),
            trailingHairline.bottomAnchor.constraint(equalTo: bottomAnchor),
            trailingHairline.widthAnchor.constraint(equalToConstant: 0.5)
        ])

        apply(theme: .defaultLight)
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

    deinit {
        dismissHoverPill()
    }

    func isPointInTabTrack(_ ptInWindow: NSPoint) -> Bool {
        guard !isHidden else { return false }
        let pt = convert(ptInWindow, from: nil)
        return bounds.contains(pt)
    }

    func tabID(atWindowPoint ptInWindow: NSPoint) -> String? {
        guard !isHidden else { return nil }
        for row in rowViews {
            let pt = row.convert(ptInWindow, from: nil)
            if row.bounds.contains(pt) { return row.tabID }
        }
        return nil
    }

    func setTearOffHiddenTab(id: String?, animated: Bool = true) {
        guard hiddenDraggedTabID != id else { return }
        hiddenDraggedTabID = id
        rebuildRows()
    }

    func updateExternalDropPlaceholder(tabID: String, insertionIndex: Int) {
        let clamped = max(0, min(displayedItems.count, insertionIndex))
        if let existing = externalDropPlaceholder, existing.tabID == tabID && existing.index == clamped {
            return
        }
        externalDropPlaceholder = (tabID, clamped)
        rebuildRows()
    }

    func clearExternalTabDropPlaceholder(animated: Bool = true) {
        guard externalDropPlaceholder != nil else { return }
        externalDropPlaceholder = nil
        if let spacer = placeholderSpacerView {
            stackView.removeArrangedSubview(spacer)
            spacer.removeFromSuperview()
            placeholderSpacerView = nil
        }
        rebuildRows()
    }

    func resolvedDropSlotRectInScreen() -> NSRect? {
        guard let win = window, let spacer = placeholderSpacerView, spacer.superview != nil else { return nil }
        capsuleHostView.layoutSubtreeIfNeeded()
        let rectInWin = spacer.convert(spacer.bounds, to: nil)
        let r = win.convertToScreen(rectInWin)
        return r.width > 4 ? r : nil
    }

    func screenRectForTab(id: String) -> NSRect? {
        guard let win = window else { return nil }
        if let row = rowViews.first(where: { $0.tabID == id }) {
            let rectInWin = row.convert(row.bounds, to: nil)
            return win.convertToScreen(rectInWin)
        }
        if let dropRect = resolvedDropSlotRectInScreen() {
            return dropRect
        }
        return nil
    }

    func dropHitTest(
        atScreenPoint screenPt: NSPoint,
        extraVerticalHysteresis: CGFloat = 0.0
    ) -> (insertionIndex: Int, slotRectInScreen: NSRect)? {
        guard !isHidden, let win = window else { return nil }
        let ptInWin = win.convertPoint(fromScreen: screenPt)
        let ptInSelf = convert(ptInWin, from: nil)
        let hitRect = NSRect(
            x: bounds.minX - 24.0,
            y: bounds.minY - (24.0 + extraVerticalHysteresis),
            width: bounds.width + 52.0,
            height: bounds.height + 48.0 + extraVerticalHysteresis * 2.0
        )
        guard hitRect.contains(ptInSelf) else { return nil }

        let visible = displayedItems
        let ptInStack = stackView.convert(ptInWin, from: nil)
        // `stackView` is unflipped (`isFlipped == false`), so index 0 sits at the top (highest Y)
        // and higher indices sit progressively lower (smaller Y).
        var insertionIndex = visible.count
        for (idx, row) in rowViews.enumerated() {
            if ptInStack.y > row.frame.midY {
                insertionIndex = idx
                break
            }
        }
        insertionIndex = max(0, min(visible.count, insertionIndex))

        if let currentPH = externalDropPlaceholder, currentPH.index == insertionIndex, let resolved = resolvedDropSlotRectInScreen() {
            return (insertionIndex, resolved)
        }
        let slotYInStack: CGFloat
        if insertionIndex < rowViews.count {
            slotYInStack = rowViews[insertionIndex].frame.minY
        } else if let last = rowViews.last {
            slotYInStack = last.frame.minY - 36.0
        } else {
            slotYInStack = 4.0
        }
        let slotInStack = NSRect(x: 2.0, y: slotYInStack, width: 32.0, height: 32.0)
        let rectInWin = stackView.convert(slotInStack, to: nil)
        return (insertionIndex, win.convertToScreen(rectInWin))
    }

    private func handleRowMouseDown(row: VerticalTabIconRowView, tabID: String, event: NSEvent) {
        guard let win = window else {
            dismissHoverPill()
            onSelectTab?(tabID)
            return
        }
        let start = event.locationInWindow
        win.isMovable = false
        while let next = win.nextEvent(matching: [.leftMouseDragged, .leftMouseUp]) {
            if next.type == .leftMouseUp {
                let pt = row.convert(next.locationInWindow, from: nil)
                if row.bounds.contains(pt) {
                    dismissHoverPill()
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
                dismissHoverPill()
                if items.count >= 2 {
                    runVerticalDragLoop(tabID: tabID, initialEvent: event, triggerEvent: next, draggedRow: row)
                    return
                }
                if items.count == 1 && canTearOffSingleTab?() == true {
                    triggerVerticalTearOff(tabID: tabID, draggedRow: row)
                    return
                }
                while let drain = win.nextEvent(matching: [.leftMouseDragged, .leftMouseUp]) {
                    if drain.type == .leftMouseUp { break }
                }
                return
            }
        }
    }

    private func runVerticalDragLoop(
        tabID: String,
        initialEvent: NSEvent,
        triggerEvent: NSEvent,
        draggedRow: VerticalTabIconRowView
    ) {
        guard let win = window, items.count >= 2 else { return }
        win.isMovable = false
        draggingTabID = tabID
        let initialOrder = items.map(\.id)

        let startPtInStack = stackView.convert(initialEvent.locationInWindow, from: nil)
        let startOriginY = draggedRow.frame.origin.y
        let minYBound: CGFloat = 4.0
        let maxYBound: CGFloat = max(minYBound, stackView.bounds.height - draggedRow.frame.height - 4.0)

        draggedRow.isDraggingElevated = true
        draggedRow.layer?.zPosition = 25

        var toreOff = false

        func processDragEvent(_ ev: NSEvent) -> Bool {
            let ptInSelf = convert(ev.locationInWindow, from: nil)
            let outsideHoriz = (ptInSelf.x < -22.0 || ptInSelf.x > bounds.width + 26.0)
            let outsideVert = (ptInSelf.y < -28.0 || ptInSelf.y > bounds.height + 28.0)
            if outsideHoriz || outsideVert {
                toreOff = true
                return false
            }

            let ptInStack = stackView.convert(ev.locationInWindow, from: nil)
            let dy = ptInStack.y - startPtInStack.y
            let desiredOriginY = max(minYBound, min(maxYBound, startOriginY + dy))

            CATransaction.begin()
            CATransaction.setDisableActions(true)
            draggedRow.layer?.transform = CATransform3DMakeTranslation(0, desiredOriginY - draggedRow.frame.origin.y, 0)
            CATransaction.commit()

            let draggedFrame = NSRect(x: draggedRow.frame.minX, y: desiredOriginY, width: draggedRow.frame.width, height: draggedRow.frame.height)
            if checkVerticalDragSwap(draggedId: tabID, draggedRow: draggedRow, draggedFrame: draggedFrame) {
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                draggedRow.layer?.transform = CATransform3DMakeTranslation(0, desiredOriginY - draggedRow.frame.origin.y, 0)
                CATransaction.commit()
            }
            return true
        }

        if processDragEvent(triggerEvent) {
            while let next = win.nextEvent(matching: [.leftMouseDragged, .leftMouseUp]) {
                if next.type == .leftMouseUp { break }
                if !processDragEvent(next) { break }
            }
        }

        let finalOrder = items.map(\.id)
        draggedRow.isDraggingElevated = false
        draggedRow.layer?.zPosition = 0

        if toreOff {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            draggedRow.layer?.transform = CATransform3DIdentity
            CATransaction.commit()
            draggingTabID = nil
            if finalOrder != initialOrder {
                onReorderTabs?(finalOrder)
            }
            triggerVerticalTearOff(tabID: tabID, draggedRow: draggedRow)
            return
        }

        CATransaction.begin()
        CATransaction.setAnimationDuration(0.16)
        CATransaction.setAnimationTimingFunction(CAMediaTimingFunction(name: .easeOut))
        draggedRow.layer?.transform = CATransform3DIdentity
        CATransaction.commit()

        draggingTabID = nil
        if finalOrder != initialOrder {
            onReorderTabs?(finalOrder)
        }
    }

    private func checkVerticalDragSwap(draggedId: String, draggedRow: VerticalTabIconRowView, draggedFrame: NSRect) -> Bool {
        guard let fromIdx = items.firstIndex(where: { $0.id == draggedId }) else { return false }
        let draggedPinned = items[fromIdx].isPinned
        // `stackView` is unflipped (`isFlipped == false`), so index 0 is at the TOP (highest Y)
        // and index `count - 1` is at the BOTTOM (lowest Y).
        var targetIdx: Int? = nil
        if fromIdx > 0 {
            // Moving UP in the rail -> higher Y
            for idx in stride(from: fromIdx - 1, through: 0, by: -1) {
                let other = items[idx]
                guard other.isPinned == draggedPinned, idx < rowViews.count else { continue }
                if draggedFrame.maxY > rowViews[idx].frame.midY + 2.0 {
                    targetIdx = idx
                } else {
                    break
                }
            }
        }
        if targetIdx == nil && fromIdx + 1 < items.count {
            // Moving DOWN in the rail -> lower Y
            for idx in (fromIdx + 1)..<items.count {
                let other = items[idx]
                guard other.isPinned == draggedPinned, idx < rowViews.count else { continue }
                if draggedFrame.minY < rowViews[idx].frame.midY - 2.0 {
                    targetIdx = idx
                } else {
                    break
                }
            }
        }
        guard let newIdx = targetIdx, newIdx != fromIdx else { return false }

        var oldYByID: [String: CGFloat] = [:]
        for r in rowViews where r.tabID != draggedId {
            oldYByID[r.tabID] = r.frame.origin.y
        }

        let moved = items.remove(at: fromIdx)
        items.insert(moved, at: newIdx)
        let movedRow = rowViews.remove(at: fromIdx)
        rowViews.insert(movedRow, at: newIdx)
        stackView.removeArrangedSubview(movedRow)
        stackView.insertArrangedSubview(movedRow, at: newIdx)
        capsuleHostView.layoutSubtreeIfNeeded()

        for r in rowViews where r.tabID != draggedId {
            if let oldY = oldYByID[r.tabID] {
                let deltaY = oldY - r.frame.origin.y
                if abs(deltaY) > 0.5, let layer = r.layer {
                    let anim = CABasicAnimation(keyPath: "transform.translation.y")
                    anim.preferFullRefreshRate()
                    anim.fromValue = deltaY
                    anim.toValue = 0.0
                    anim.duration = 0.16
                    anim.timingFunction = CAMediaTimingFunction(controlPoints: 0.22, 1.0, 0.36, 1.0)
                    layer.add(anim, forKey: "verticalTabSlide")
                }
            }
        }
        return true
    }

    private func triggerVerticalTearOff(tabID: String, draggedRow: VerticalTabIconRowView) {
        let mouseScreen = NSEvent.mouseLocation
        let pillW: CGFloat = 170.0
        let pillH: CGFloat = SafariMetrics.tabInnerHeight
        let pillRect = NSRect(
            x: mouseScreen.x - pillW * 0.5,
            y: mouseScreen.y - pillH * 0.5,
            width: pillW,
            height: pillH
        )
        let cursorOffset = NSPoint(x: pillW * 0.5, y: pillH * 0.5)
        onBeginTabTearOff?(tabID, pillRect, cursorOffset, mouseScreen)
    }

    func update(items newItems: [TabPresentationItem]) {
        guard draggingTabID == nil else { return }
        self.items = newItems
        let validIDs = Set(newItems.map(\.id))
        if let hid = hoveredTabID, !validIDs.contains(hid) {
            dismissHoverPill()
        }
        rebuildRows()
    }

    private func rebuildRows() {
        let visible = displayedItems
        let validIDs = Set(visible.map(\.id))
        var existingByID: [String: VerticalTabIconRowView] = [:]
        for row in rowViews { existingByID[row.tabID] = row }

        let oldOrder = rowViews.map(\.tabID)
        let newOrder = visible.map(\.id)
        if oldOrder == newOrder && externalDropPlaceholder == nil && placeholderSpacerView == nil {
            for (idx, item) in visible.enumerated() {
                rowViews[idx].configure(item: item, isDark: theme.prefersLightInk)
            }
            return
        }

        for v in stackView.arrangedSubviews {
            stackView.removeArrangedSubview(v)
            if let row = v as? VerticalTabIconRowView, !validIDs.contains(row.tabID) {
                row.removeFromSuperview()
            } else if v === placeholderSpacerView {
                v.removeFromSuperview()
            }
        }
        placeholderSpacerView = nil

        var nextRows: [VerticalTabIconRowView] = []
        for item in visible {
            let row: VerticalTabIconRowView
            if let reused = existingByID[item.id] {
                row = reused
                row.configure(item: item, isDark: theme.prefersLightInk)
            } else {
                row = VerticalTabIconRowView(item: item, isDark: theme.prefersLightInk)
                row.onSelect = { [weak self] id in
                    self?.dismissHoverPill()
                    self?.onSelectTab?(id)
                }
                row.onClose = { [weak self] id in
                    self?.dismissHoverPill()
                    self?.onCloseTab?(id)
                }
                row.onMouseDownTrack = { [weak self, weak row] event in
                    guard let self, let row else { return }
                    self.handleRowMouseDown(row: row, tabID: row.tabID, event: event)
                }
                row.onHover = { [weak self, weak row] hovered in
                    guard let self, let row else { return }
                    let currentItem = self.items.first(where: { $0.id == row.tabID }) ?? row.currentItem
                    if hovered {
                        self.hoveredTabID = currentItem.id
                        self.onTabHoverChanged?(currentItem.id, row, true)
                    } else if self.hoveredTabID == currentItem.id {
                        self.hoveredTabID = nil
                        self.onTabHoverChanged?(currentItem.id, row, false)
                    }
                }
            }
            stackView.addArrangedSubview(row)
            nextRows.append(row)
        }
        rowViews = nextRows

        if let ph = externalDropPlaceholder {
            let spacer = NSView()
            spacer.translatesAutoresizingMaskIntoConstraints = false
            spacer.wantsLayer = true
            spacer.layer?.cornerRadius = 15.0
            spacer.layer?.backgroundColor = (theme.prefersLightInk
                ? NSColor.white.withAlphaComponent(0.10)
                : NSColor.black.withAlphaComponent(0.06)).cgColor
            NSLayoutConstraint.activate([
                spacer.widthAnchor.constraint(equalToConstant: 32),
                spacer.heightAnchor.constraint(equalToConstant: 32)
            ])
            let idx = max(0, min(stackView.arrangedSubviews.count, ph.index))
            stackView.insertArrangedSubview(spacer, at: idx)
            placeholderSpacerView = spacer
        }
    }

    func apply(theme: AdaptiveChromeTheme) {
        self.theme = theme
        let isDark = theme.prefersLightInk
        // The unified L-shaped ToolbarGlassView renders the continuous glass/frosted surface behind both
        // the top toolbar and this vertical rail, so the rail itself stays transparent with no separate box.
        capsuleGlassView?.isHidden = true
        capsuleHostView.layer?.backgroundColor = NSColor.clear.cgColor
        layer?.backgroundColor = NSColor.clear.cgColor
        trailingHairline.isHidden = true
        for row in rowViews {
            row.apply(isDark: isDark)
        }
    }

    func dismissHoverPill() {
        dismissWorkItem?.cancel()
        dismissWorkItem = nil
        let prevID = hoveredTabID ?? activePillTabID
        isPointerInPill = false
        hoveredTabID = nil
        activePillTabID = nil
        if let prevID {
            onTabHoverChanged?(prevID, self, false)
        }
        guard let panel = hoverPopoverPanel else { return }
        panel.parent?.removeChildWindow(panel)
        panel.orderOut(nil)
        hoverPopoverPanel = nil
    }

    private func scheduleDismissIfPointerOutside() {
        dismissWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            if self.hoveredTabID == nil && !self.isPointerInPill {
                self.dismissHoverPill()
            }
        }
        dismissWorkItem = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.11, execute: work)
    }

    private func presentHoverPill(for item: TabPresentationItem, anchoredTo row: NSView) {
        dismissWorkItem?.cancel()
        dismissWorkItem = nil
        if let existing = hoverPopoverPanel {
            existing.parent?.removeChildWindow(existing)
            existing.orderOut(nil)
            hoverPopoverPanel = nil
        }
        guard let parentWin = window else { return }

        let canClose = items.count > 1
        let isStart = (item.url == nil || item.url?.scheme == "safarium")
        let titleText = isStart ? "Start Page" : (item.title.isEmpty ? URLInputNormalizer.displayDomain(for: item.url) : item.title)
        let font = NSFont.systemFont(ofSize: 12.5, weight: .medium)
        let textW = ceil((titleText as NSString).size(withAttributes: [.font: font]).width)
        let bridgeLead: CGFloat = 6.0
        let pillW = min(224.0, max(96.0, textW + (canClose ? 48.0 : 28.0)))
        let pillH: CGFloat = 28.0

        let rowRectInWin = row.convert(row.bounds, to: nil)
        let rowScreenRect = parentWin.convertToScreen(rowRectInWin)
        let railRightInWin = convert(NSPoint(x: bounds.maxX, y: 0), to: nil)
        let railRightScreenX = parentWin.convertToScreen(NSRect(origin: railRightInWin, size: .zero)).origin.x

        let panelRect = NSRect(
            x: railRightScreenX,
            y: round(rowScreenRect.midY - pillH * 0.5),
            width: bridgeLead + pillW,
            height: pillH
        )

        let panel = NSPanel(
            contentRect: panelRect,
            styleMask: [.borderless, .nonactivatingPanel],
            backing: .buffered,
            defer: false
        )
        panel.isOpaque = false
        panel.backgroundColor = .clear
        panel.hasShadow = true
        panel.ignoresMouseEvents = false
        panel.level = .floating
        panel.collectionBehavior = [.transient, .ignoresCycle, .fullScreenAuxiliary]
        panel.isExcludedFromWindowsMenu = true
        panel.alphaValue = 0.0

        let host = VerticalHoverPillHostView(
            frame: NSRect(origin: .zero, size: panelRect.size),
            pillOriginX: bridgeLead,
            pillSize: NSSize(width: pillW, height: pillH),
            titleText: titleText,
            canClose: canClose,
            theme: theme
        )
        host.onHoverChanged = { [weak self] inside in
            guard let self else { return }
            self.isPointerInPill = inside
            if inside {
                self.dismissWorkItem?.cancel()
                self.dismissWorkItem = nil
            } else {
                self.scheduleDismissIfPointerOutside()
            }
        }
        host.onSelect = { [weak self] in
            self?.dismissHoverPill()
            self?.onSelectTab?(item.id)
        }
        host.onClose = { [weak self] in
            self?.dismissHoverPill()
            self?.onCloseTab?(item.id)
        }

        panel.contentView = host
        parentWin.addChildWindow(panel, ordered: .above)
        panel.orderFront(nil)
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.12
            panel.animator().alphaValue = 1.0
        }
        self.activePillTabID = item.id
        self.hoverPopoverPanel = panel
    }
}

private final class VerticalHoverPillHostView: NSView {
    var onHoverChanged: ((Bool) -> Void)?
    var onSelect: (() -> Void)?
    var onClose: (() -> Void)?

    private let canClose: Bool
    private let isDark: Bool
    private let pillFrame: NSRect
    private let closeHitRect: NSRect
    private let closeButtonView = NSImageView()
    private var tracking: NSTrackingArea?
    private var isCloseHovered = false

    init(
        frame frameRect: NSRect,
        pillOriginX: CGFloat,
        pillSize: NSSize,
        titleText: String,
        canClose: Bool,
        theme: AdaptiveChromeTheme
    ) {
        self.canClose = canClose
        self.isDark = theme.prefersLightInk
        self.pillFrame = NSRect(x: pillOriginX, y: 0, width: pillSize.width, height: pillSize.height)
        self.closeHitRect = NSRect(x: pillOriginX + 5, y: 4, width: 20, height: 20)
        super.init(frame: frameRect)
        wantsLayer = true

        let content = NSView(frame: NSRect(origin: .zero, size: pillSize))
        content.wantsLayer = true

        let lbl = NSTextField(labelWithString: titleText)
        lbl.translatesAutoresizingMaskIntoConstraints = false
        lbl.font = NSFont.systemFont(ofSize: 12.5, weight: .medium)
        lbl.textColor = isDark ? NSColor.white.withAlphaComponent(0.94) : NSColor.black.withAlphaComponent(0.86)
        lbl.lineBreakMode = .byTruncatingTail
        content.addSubview(lbl)

        if canClose {
            closeButtonView.translatesAutoresizingMaskIntoConstraints = false
            closeButtonView.image = NSImage(systemSymbolName: "xmark.circle.fill", accessibilityDescription: "Close Tab")?
                .withSymbolConfiguration(.init(pointSize: 13.5, weight: .regular))
            closeButtonView.contentTintColor = isDark ? NSColor.white.withAlphaComponent(0.56) : NSColor.black.withAlphaComponent(0.42)
            content.addSubview(closeButtonView)

            NSLayoutConstraint.activate([
                closeButtonView.leadingAnchor.constraint(equalTo: content.leadingAnchor, constant: 8),
                closeButtonView.centerYAnchor.constraint(equalTo: content.centerYAnchor),
                closeButtonView.widthAnchor.constraint(equalToConstant: 15),
                closeButtonView.heightAnchor.constraint(equalToConstant: 15),

                lbl.leadingAnchor.constraint(equalTo: closeButtonView.trailingAnchor, constant: 6),
                lbl.trailingAnchor.constraint(equalTo: content.trailingAnchor, constant: -12),
                lbl.centerYAnchor.constraint(equalTo: content.centerYAnchor)
            ])
        } else {
            NSLayoutConstraint.activate([
                lbl.leadingAnchor.constraint(equalTo: content.leadingAnchor, constant: 12),
                lbl.trailingAnchor.constraint(equalTo: content.trailingAnchor, constant: -12),
                lbl.centerYAnchor.constraint(equalTo: content.centerYAnchor)
            ])
        }

        if #available(macOS 26.0, *) {
            let glass = NSGlassEffectView(frame: pillFrame)
            glass.style = .regular
            glass.appearance = theme.preferredAppearance
            glass.cornerRadius = pillSize.height * 0.5
            glass.contentView = content
            addSubview(glass)
        } else {
            content.frame = pillFrame
            content.layer?.cornerRadius = pillSize.height * 0.5
            content.layer?.cornerCurve = .continuous
            content.layer?.backgroundColor = (isDark ? NSColor(white: 0.16, alpha: 0.94) : NSColor.white.withAlphaComponent(0.95)).cgColor
            addSubview(content)
        }
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let tracking { removeTrackingArea(tracking) }
        let ta = NSTrackingArea(
            rect: bounds,
            options: [.mouseEnteredAndExited, .mouseMoved, .activeAlways, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(ta)
        tracking = ta
    }

    override func mouseEntered(with event: NSEvent) {
        onHoverChanged?(true)
        updateCloseHover(event)
    }

    override func mouseMoved(with event: NSEvent) {
        updateCloseHover(event)
    }

    override func mouseExited(with event: NSEvent) {
        isCloseHovered = false
        applyCloseTint()
        onHoverChanged?(false)
    }

    override func mouseDown(with event: NSEvent) {
        let pt = convert(event.locationInWindow, from: nil)
        if canClose && closeHitRect.contains(pt) {
            onClose?()
        } else if pillFrame.contains(pt) {
            onSelect?()
        }
    }

    override func otherMouseDown(with event: NSEvent) {
        if event.buttonNumber == 2 {
            if canClose { onClose?() }
        } else {
            super.otherMouseDown(with: event)
        }
    }

    private func updateCloseHover(_ event: NSEvent) {
        let pt = convert(event.locationInWindow, from: nil)
        let nowHovered = canClose && closeHitRect.contains(pt)
        if nowHovered != isCloseHovered {
            isCloseHovered = nowHovered
            applyCloseTint()
        }
    }

    private func applyCloseTint() {
        if isCloseHovered {
            closeButtonView.contentTintColor = isDark ? NSColor.white.withAlphaComponent(0.94) : NSColor(white: 0.12, alpha: 0.90)
        } else {
            closeButtonView.contentTintColor = isDark ? NSColor.white.withAlphaComponent(0.56) : NSColor.black.withAlphaComponent(0.42)
        }
    }
}

private final class VerticalTabIconRowView: NSView {
    var onSelect: ((String) -> Void)?
    var onClose: ((String) -> Void)?
    var onMouseDownTrack: ((NSEvent) -> Void)?
    var onHover: ((Bool) -> Void)?
    var isDraggingElevated: Bool = false {
        didSet {
            guard oldValue != isDraggingElevated else { return }
            apply(isDark: isDark)
        }
    }
    override var mouseDownCanMoveWindow: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    var tabID: String { item.id }
    var currentItem: TabPresentationItem { item }
    private var item: TabPresentationItem
    private let circleFill = NSView()
    private let iconView = NSImageView()
    private var tracking: NSTrackingArea?
    private var isHovered = false
    private var springLoadHighlight: NSSpringLoadingHighlight = .none
    private var isDark: Bool

    func setSpringLoadHighlight(_ highlight: NSSpringLoadingHighlight) {
        guard springLoadHighlight != highlight else { return }
        springLoadHighlight = highlight
        apply(isDark: isDark)
    }

    func configure(item: TabPresentationItem, isDark: Bool) {
        self.item = item
        apply(isDark: isDark)
    }

    init(item: TabPresentationItem, isDark: Bool) {
        self.item = item
        self.isDark = isDark
        super.init(frame: .zero)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true

        circleFill.translatesAutoresizingMaskIntoConstraints = false
        circleFill.wantsLayer = true
        circleFill.layer?.cornerRadius = 15.0
        addSubview(circleFill)

        iconView.translatesAutoresizingMaskIntoConstraints = false
        iconView.imageScaling = .scaleProportionallyDown
        addSubview(iconView)

        NSLayoutConstraint.activate([
            widthAnchor.constraint(equalToConstant: 32),
            heightAnchor.constraint(equalToConstant: 32),

            circleFill.centerXAnchor.constraint(equalTo: centerXAnchor),
            circleFill.centerYAnchor.constraint(equalTo: centerYAnchor),
            circleFill.widthAnchor.constraint(equalToConstant: 30),
            circleFill.heightAnchor.constraint(equalToConstant: 30),

            iconView.centerXAnchor.constraint(equalTo: centerXAnchor),
            iconView.centerYAnchor.constraint(equalTo: centerYAnchor),
            iconView.widthAnchor.constraint(equalToConstant: 16),
            iconView.heightAnchor.constraint(equalToConstant: 16)
        ])

        apply(isDark: isDark)
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let tracking { removeTrackingArea(tracking) }
        let ta = NSTrackingArea(rect: bounds, options: [.mouseEnteredAndExited, .activeAlways, .inVisibleRect], owner: self, userInfo: nil)
        addTrackingArea(ta)
        tracking = ta
    }

    func apply(isDark: Bool) {
        self.isDark = isDark
        let isStart = (item.url == nil || item.url?.scheme == "safarium")
        if let fav = item.favicon, !isStart {
            iconView.image = fav
            iconView.contentTintColor = nil
        } else {
            iconView.image = NSImage(
                systemSymbolName: isStart ? "star" : "globe",
                accessibilityDescription: nil
            )?.withSymbolConfiguration(.init(pointSize: 14.0, weight: .regular))
            iconView.contentTintColor = isDark ? NSColor.white.withAlphaComponent(0.75) : NSColor.black.withAlphaComponent(0.62)
        }

        if isDraggingElevated {
            circleFill.layer?.backgroundColor = (isDark ? NSColor.white.withAlphaComponent(0.24) : NSColor.black.withAlphaComponent(0.14)).cgColor
            circleFill.layer?.borderWidth = 0.0
        } else if springLoadHighlight == .emphasized {
            circleFill.layer?.backgroundColor = (isDark ? NSColor.white.withAlphaComponent(0.22) : NSColor.black.withAlphaComponent(0.14)).cgColor
            circleFill.layer?.borderWidth = 0.0
        } else if item.isSelected {
            circleFill.layer?.backgroundColor = NSColor.controlAccentColor.withAlphaComponent(isDark ? 0.30 : 0.18).cgColor
            circleFill.layer?.borderWidth = 1.25
            circleFill.layer?.borderColor = NSColor.controlAccentColor.withAlphaComponent(isDark ? 0.72 : 0.58).cgColor
        } else if item.isActive {
            circleFill.layer?.backgroundColor = (isDark ? NSColor.white.withAlphaComponent(0.14) : NSColor.black.withAlphaComponent(0.075)).cgColor
            circleFill.layer?.borderWidth = 0.0
        } else if isHovered || springLoadHighlight == .standard {
            circleFill.layer?.backgroundColor = (isDark ? NSColor.white.withAlphaComponent(0.08) : NSColor.black.withAlphaComponent(0.045)).cgColor
            circleFill.layer?.borderWidth = 0.0
        } else {
            circleFill.layer?.backgroundColor = NSColor.clear.cgColor
            circleFill.layer?.borderWidth = 0.0
        }
    }

    override func mouseEntered(with event: NSEvent) {
        isHovered = true
        apply(isDark: isDark)
        onHover?(true)
    }

    override func mouseExited(with event: NSEvent) {
        isHovered = false
        apply(isDark: isDark)
        onHover?(false)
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
        let wasHovered = isHovered
        isHovered = false
        if wasHovered {
            apply(isDark: isDark)
            onHover?(false)
        }
    }

    override func mouseDown(with event: NSEvent) {
        if let onMouseDownTrack {
            onMouseDownTrack(event)
        } else {
            clearHoverOnDetach()
            onSelect?(item.id)
        }
    }

    override func otherMouseDown(with event: NSEvent) {
        if event.buttonNumber == 2 {
            clearHoverOnDetach()
            onClose?(item.id)
        } else {
            super.otherMouseDown(with: event)
        }
    }
}

private final class VerticalFlippedView: NSView {
    override var isFlipped: Bool { true }
}

private final class VerticalFlippedClipView: NSClipView {
    override var isFlipped: Bool { true }
}

// MARK: - Private Browsing Native Safari Biometric Touch ID Lock Overlay

/// Clean solid padlock silhouette matching macOS 27 Safari's Private Browsing Locked screen (`55 × 77.5 pt`).
private final class SafariLockedPadlockGlyphView: NSView {
    override var isFlipped: Bool { true }

    override func draw(_ dirtyRect: NSRect) {
        let isDark = effectiveAppearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua
        let fillColor = isDark
            ? NSColor.white.withAlphaComponent(0.18)
            : NSColor(srgbRed: 230.0 / 255.0, green: 230.0 / 255.0, blue: 230.0 / 255.0, alpha: 1.0)
        fillColor.setFill()
        fillColor.setStroke()

        let w = bounds.width
        let h = bounds.height

        // Shackle arc (top rounded U-arch entering the padlock body).
        let shackleStroke: CGFloat = round(w * 0.135)
        let archW = w * 0.54
        let archR = archW * 0.5
        let archCx = w * 0.5
        let archCy = shackleStroke * 0.5 + archR
        let bodyTop = round(h * 0.415)

        let shackle = NSBezierPath()
        shackle.lineWidth = shackleStroke
        shackle.lineCapStyle = .butt
        shackle.move(to: NSPoint(x: archCx - archR, y: bodyTop + 4))
        shackle.line(to: NSPoint(x: archCx - archR, y: archCy))
        shackle.appendArc(
            withCenter: NSPoint(x: archCx, y: archCy),
            radius: archR,
            startAngle: 180,
            endAngle: 0,
            clockwise: false
        )
        shackle.line(to: NSPoint(x: archCx + archR, y: bodyTop + 4))
        shackle.stroke()

        // Solid rounded-rectangle padlock body.
        let bodyRect = NSRect(x: 0, y: bodyTop, width: w, height: h - bodyTop)
        let bodyRadius = round(w * 0.155)
        NSBezierPath(roundedRect: bodyRect, xRadius: bodyRadius, yRadius: bodyRadius).fill()
    }
}

/// Full-capsule `"Use Password..."` pill button matching macOS 27 Safari's Private Browsing Locked screen (`220 × 28 pt`).
final class SafariLockPillButton: NSView {
    var onClick: (() -> Void)?
    private let titleLabel = NSTextField(labelWithString: "Use Password...")
    private var isPressedInside = false { didSet { if oldValue != isPressedInside { needsDisplay = true } } }
    private var isTrackingPress = false

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true

        titleLabel.translatesAutoresizingMaskIntoConstraints = false
        titleLabel.font = NSFont.systemFont(ofSize: 13.0, weight: .medium)
        titleLabel.textColor = .labelColor
        titleLabel.alignment = .center
        titleLabel.isSelectable = false
        addSubview(titleLabel)

        NSLayoutConstraint.activate([
            widthAnchor.constraint(equalToConstant: 220),
            heightAnchor.constraint(equalToConstant: 28),
            titleLabel.centerXAnchor.constraint(equalTo: centerXAnchor),
            titleLabel.centerYAnchor.constraint(equalTo: centerYAnchor)
        ])

        setAccessibilityElement(true)
        setAccessibilityRole(.button)
        setAccessibilityLabel("Use Password...")
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

    override func draw(_ dirtyRect: NSRect) {
        let isDark = effectiveAppearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua
        let bg: NSColor
        if isPressedInside {
            bg = isDark
                ? NSColor.white.withAlphaComponent(0.22)
                : NSColor(srgbRed: 218.0 / 255.0, green: 218.0 / 255.0, blue: 218.0 / 255.0, alpha: 1.0)
        } else {
            bg = isDark
                ? NSColor.white.withAlphaComponent(0.14)
                : NSColor(srgbRed: 236.0 / 255.0, green: 236.0 / 255.0, blue: 236.0 / 255.0, alpha: 1.0)
        }
        let path = NSBezierPath(roundedRect: bounds, xRadius: bounds.height * 0.5, yRadius: bounds.height * 0.5)
        bg.setFill()
        path.fill()
    }

    override func mouseDown(with event: NSEvent) {
        isTrackingPress = true
        isPressedInside = true
    }

    override func mouseDragged(with event: NSEvent) {
        guard isTrackingPress else { return }
        isPressedInside = bounds.contains(convert(event.locationInWindow, from: nil))
    }

    override func mouseUp(with event: NSEvent) {
        let shouldFire = isTrackingPress && bounds.contains(convert(event.locationInWindow, from: nil))
        isTrackingPress = false
        isPressedInside = false
        if shouldFire {
            onClick?()
        }
    }

    override func accessibilityPerformPress() -> Bool {
        onClick?()
        return true
    }
}

final class PrivateWindowLockOverlayView: NSView, NSTextFieldDelegate {
    enum Mode: Equatable {
        case biometric
        case password
    }

    var onUnlockRequested: (() -> Void)?
    var authenticatorFactory: () -> BiometricAuthEvaluating = {
        SystemBiometricAuthenticator()
    }
    /// Verifies a password entered into the inline field. Defaults to macOS OpenDirectory local-user verification.
    var passwordVerifier: (String) -> Bool = { password in
        PrivateWindowLockOverlayView.verifyCurrentUserLoginPassword(password)
    }

    let scannerView = SafariBiometricScannerView()
    private(set) var mode: Mode = .biometric
    private var activeAuthenticator: BiometricAuthEvaluating?
    private var evaluationInFlight = false
    private var pendingUnlockHandler: (() -> Void)?
    private var pendingReason: String = "Unlock Private Browsing"

    private let titlebarHairline = NSView()
    private let iconContainer = NSView()
    private let padlockView = SafariLockedPadlockGlyphView()
    private let touchIDBadgeCircle = NSView()
    private let titleLabel = NSTextField(labelWithString: "Private Browsing Is Locked")
    private let subtitleLabel = NSTextField(labelWithString: "")
    private let actionSlot = NSView()
    let usePasswordButton = SafariLockPillButton()
    let passwordField = NSSecureTextField()

    private static var currentUserDisplayName: String {
        let full = NSFullUserName().trimmingCharacters(in: .whitespacesAndNewlines)
        return full.isEmpty ? NSUserName() : full
    }

    static func verifyCurrentUserLoginPassword(_ password: String) -> Bool {
        guard !password.isEmpty else { return false }
        do {
            let session = ODSession.default()
            let node = try ODNode(session: session, type: ODNodeType(kODNodeTypeLocalNodes))
            let record = try node.record(
                withRecordType: kODRecordTypeUsers,
                name: NSUserName(),
                attributes: nil
            )
            try record.verifyPassword(password)
            return true
        } catch {
            return false
        }
    }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true

        // Subtle 0.5pt hairline beneath the clean 52pt titlebar (traffic lights stay visible above).
        titlebarHairline.translatesAutoresizingMaskIntoConstraints = false
        titlebarHairline.wantsLayer = true
        addSubview(titlebarHairline)

        // Centered content container below the 52pt titlebar.
        let contentArea = NSView()
        contentArea.translatesAutoresizingMaskIntoConstraints = false
        addSubview(contentArea)

        // Padlock (55 x 77.5 pt) + bottom-right overlapping circular white Touch ID badge (40 x 40 pt).
        iconContainer.translatesAutoresizingMaskIntoConstraints = false
        iconContainer.wantsLayer = true
        iconContainer.layer?.masksToBounds = false

        padlockView.translatesAutoresizingMaskIntoConstraints = false
        iconContainer.addSubview(padlockView)

        touchIDBadgeCircle.translatesAutoresizingMaskIntoConstraints = false
        touchIDBadgeCircle.wantsLayer = true
        touchIDBadgeCircle.layer?.cornerRadius = 18.0
        touchIDBadgeCircle.layer?.masksToBounds = false
        touchIDBadgeCircle.layer?.shadowColor = NSColor.black.cgColor
        touchIDBadgeCircle.layer?.shadowOpacity = 0.16
        touchIDBadgeCircle.layer?.shadowRadius = 4.5
        touchIDBadgeCircle.layer?.shadowOffset = CGSize(width: 0, height: -2)
        iconContainer.addSubview(touchIDBadgeCircle)

        scannerView.defaultPromptText = "Unlock with Touch ID"
        scannerView.configureBadgeOnlyMode(stageDiameter: 30, glyphDiameter: 28)
        scannerView.onActivateScanner = { [weak self] in
            self?.onUnlockRequested?()
        }
        touchIDBadgeCircle.addSubview(scannerView)

        titleLabel.translatesAutoresizingMaskIntoConstraints = false
        titleLabel.font = NSFont.systemFont(ofSize: 22.0, weight: .bold)
        titleLabel.textColor = .labelColor
        titleLabel.alignment = .center
        titleLabel.isSelectable = false

        subtitleLabel.translatesAutoresizingMaskIntoConstraints = false
        subtitleLabel.font = NSFont.systemFont(ofSize: 16.0, weight: .regular)
        subtitleLabel.textColor = .labelColor
        subtitleLabel.alignment = .center
        subtitleLabel.isSelectable = false

        actionSlot.translatesAutoresizingMaskIntoConstraints = false
        usePasswordButton.onClick = { [weak self] in
            self?.switchToPasswordMode(focusField: true)
        }
        actionSlot.addSubview(usePasswordButton)

        passwordField.translatesAutoresizingMaskIntoConstraints = false
        passwordField.placeholderString = "Password"
        passwordField.font = NSFont.systemFont(ofSize: 13.0, weight: .regular)
        passwordField.bezelStyle = .roundedBezel
        passwordField.controlSize = .regular
        passwordField.focusRingType = .default
        passwordField.delegate = self
        passwordField.target = self
        passwordField.action = #selector(submitInlinePassword)
        passwordField.isHidden = true
        actionSlot.addSubview(passwordField)

        contentArea.addSubview(iconContainer)
        contentArea.addSubview(titleLabel)
        contentArea.addSubview(subtitleLabel)
        contentArea.addSubview(actionSlot)

        NSLayoutConstraint.activate([
            titlebarHairline.leadingAnchor.constraint(equalTo: leadingAnchor),
            titlebarHairline.trailingAnchor.constraint(equalTo: trailingAnchor),
            titlebarHairline.topAnchor.constraint(equalTo: topAnchor, constant: SafariMetrics.toolbarHeight),
            titlebarHairline.heightAnchor.constraint(equalToConstant: 0.5),

            contentArea.leadingAnchor.constraint(equalTo: leadingAnchor),
            contentArea.trailingAnchor.constraint(equalTo: trailingAnchor),
            contentArea.topAnchor.constraint(equalTo: titlebarHairline.bottomAnchor),
            contentArea.bottomAnchor.constraint(equalTo: bottomAnchor),

            // Title sits right around the vertical center of the content area (matching Safari PNG1/PNG2 y=468..489).
            titleLabel.centerXAnchor.constraint(equalTo: contentArea.centerXAnchor),
            titleLabel.centerYAnchor.constraint(equalTo: contentArea.centerYAnchor, constant: -5),

            // Padlock sits 34pt above title, centered horizontally (matching Safari y=358..433).
            iconContainer.centerXAnchor.constraint(equalTo: contentArea.centerXAnchor),
            iconContainer.bottomAnchor.constraint(equalTo: titleLabel.topAnchor, constant: -34),
            iconContainer.widthAnchor.constraint(equalToConstant: 54),
            iconContainer.heightAnchor.constraint(equalToConstant: 76),

            padlockView.leadingAnchor.constraint(equalTo: iconContainer.leadingAnchor),
            padlockView.trailingAnchor.constraint(equalTo: iconContainer.trailingAnchor),
            padlockView.topAnchor.constraint(equalTo: iconContainer.topAnchor),
            padlockView.bottomAnchor.constraint(equalTo: iconContainer.bottomAnchor),

            // Circular Touch ID badge overlaps bottom-right corner of the padlock (exact Safari geometry).
            touchIDBadgeCircle.widthAnchor.constraint(equalToConstant: 36),
            touchIDBadgeCircle.heightAnchor.constraint(equalToConstant: 36),
            touchIDBadgeCircle.leadingAnchor.constraint(equalTo: padlockView.trailingAnchor, constant: -14),
            touchIDBadgeCircle.topAnchor.constraint(equalTo: padlockView.bottomAnchor, constant: -24),

            scannerView.centerXAnchor.constraint(equalTo: touchIDBadgeCircle.centerXAnchor),
            scannerView.centerYAnchor.constraint(equalTo: touchIDBadgeCircle.centerYAnchor),

            subtitleLabel.centerXAnchor.constraint(equalTo: contentArea.centerXAnchor),
            subtitleLabel.topAnchor.constraint(equalTo: titleLabel.bottomAnchor, constant: 6),
            subtitleLabel.leadingAnchor.constraint(greaterThanOrEqualTo: contentArea.leadingAnchor, constant: 32),
            subtitleLabel.trailingAnchor.constraint(lessThanOrEqualTo: contentArea.trailingAnchor, constant: -32),

            actionSlot.centerXAnchor.constraint(equalTo: contentArea.centerXAnchor),
            actionSlot.topAnchor.constraint(equalTo: subtitleLabel.bottomAnchor, constant: 19),
            actionSlot.widthAnchor.constraint(equalToConstant: 220),
            actionSlot.heightAnchor.constraint(equalToConstant: 28),

            usePasswordButton.centerXAnchor.constraint(equalTo: actionSlot.centerXAnchor),
            usePasswordButton.centerYAnchor.constraint(equalTo: actionSlot.centerYAnchor),

            passwordField.leadingAnchor.constraint(equalTo: actionSlot.leadingAnchor),
            passwordField.trailingAnchor.constraint(equalTo: actionSlot.trailingAnchor),
            passwordField.centerYAnchor.constraint(equalTo: actionSlot.centerYAnchor),
            passwordField.heightAnchor.constraint(equalToConstant: 26)
        ])

        applyModeUI(focusField: false)
        syncSurfaceColors()
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

    override func viewDidChangeEffectiveAppearance() {
        super.viewDidChangeEffectiveAppearance()
        syncSurfaceColors()
    }

    private func syncSurfaceColors() {
        let isDark = effectiveAppearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua
        layer?.backgroundColor = (isDark
            ? NSColor(srgbRed: 30.0 / 255.0, green: 30.0 / 255.0, blue: 30.0 / 255.0, alpha: 1.0)
            : NSColor.white).cgColor
        titlebarHairline.layer?.backgroundColor = (isDark
            ? NSColor.white.withAlphaComponent(0.08)
            : NSColor(srgbRed: 244.0 / 255.0, green: 244.0 / 255.0, blue: 244.0 / 255.0, alpha: 1.0)).cgColor
        touchIDBadgeCircle.layer?.backgroundColor = (isDark
            ? NSColor(srgbRed: 44.0 / 255.0, green: 44.0 / 255.0, blue: 46.0 / 255.0, alpha: 1.0)
            : NSColor.white).cgColor
        padlockView.needsDisplay = true
        usePasswordButton.needsDisplay = true
    }

    private func applyModeUI(focusField: Bool) {
        let user = Self.currentUserDisplayName
        switch mode {
        case .biometric:
            touchIDBadgeCircle.isHidden = false
            usePasswordButton.isHidden = false
            passwordField.isHidden = true
            passwordField.stringValue = ""
            subtitleLabel.stringValue = "Touch ID or enter the password for the user “\(user)” to view locked tabs."
        case .password:
            touchIDBadgeCircle.isHidden = true
            usePasswordButton.isHidden = true
            passwordField.isHidden = false
            subtitleLabel.stringValue = "Enter the password for the user “\(user)” to view locked tabs."
            if focusField {
                DispatchQueue.main.async { [weak self] in
                    guard let self, self.mode == .password, !self.isHidden else { return }
                    self.window?.makeFirstResponder(self.passwordField)
                }
            }
        }
    }

    func switchToPasswordMode(focusField: Bool = true) {
        mode = .password
        applyModeUI(focusField: focusField)
    }

    func switchToBiometricMode() {
        mode = .biometric
        applyModeUI(focusField: false)
    }

    func resetScannerState() {
        cancelPendingAuthentication()
        passwordField.stringValue = ""
        mode = .biometric
        applyModeUI(focusField: false)
        scannerView.setState(.idle, animated: false)
    }

    /// Sets the unlock action before any biometric attempt, so the inline password works on its own too.
    func armUnlock(_ onUnlocked: @escaping () -> Void) {
        pendingUnlockHandler = onUnlocked
    }

    /// The inline password field is being edited (its field editor has keyboard focus).
    var isEditingPassword: Bool {
        guard mode == .password, !passwordField.isHidden,
              let editor = window?.firstResponder as? NSTextView, editor.isFieldEditor else { return false }
        return editor.delegate === passwordField
    }

    /// Lock content settles in (slight scale-up + fade) while the overlay itself fades over the page.
    func playLockedEntrance() {
        guard !MotionPreference.reduced else { return }
        for view in [iconContainer, titleLabel, subtitleLabel, actionSlot] {
            view.wantsLayer = true
            guard let layer = view.layer else { continue }
            let bounds = layer.bounds
            let scale = CABasicAnimation(keyPath: "transform")
            var t = CATransform3DIdentity
            t = CATransform3DTranslate(t, bounds.midX, bounds.midY, 0)
            t = CATransform3DScale(t, 0.96, 0.96, 1)
            t = CATransform3DTranslate(t, -bounds.midX, -bounds.midY, 0)
            scale.fromValue = NSValue(caTransform3D: t)
            scale.toValue = NSValue(caTransform3D: CATransform3DIdentity)
            let fade = CABasicAnimation(keyPath: "opacity")
            fade.fromValue = 0.0
            fade.toValue = 1.0
            let group = CAAnimationGroup()
            group.animations = [scale, fade]
            group.duration = 0.5
            group.timingFunction = CAMediaTimingFunction(controlPoints: 0.22, 0.61, 0.36, 1.0)
            layer.add(group, forKey: "sxLockEntrance")
        }
    }

    func cancelPendingAuthentication() {
        evaluationInFlight = false
        activeAuthenticator?.invalidate()
        activeAuthenticator = nil
    }

    func beginBiometricUnlock(reason: String, onUnlocked: @escaping () -> Void) {
        pendingReason = reason
        pendingUnlockHandler = onUnlocked
        guard !evaluationInFlight else { return }
        let auth = authenticatorFactory()
        // No biometrics (or no auth at all): never fail open, the login password is always required instead.
        if !auth.canEvaluateBiometricsOrWatch {
            switchToPasswordMode(focusField: true)
            scannerView.setState(.fallbackPassword, animated: false)
            return
        }
        evaluationInFlight = true
        activeAuthenticator?.invalidate()
        activeAuthenticator = auth
        if let laView = auth.makeEmbeddedAuthView(controlSize: .regular) {
            scannerView.attachEmbeddedAuthenticationView(laView)
        }
        if mode != .password {
            mode = .biometric
            applyModeUI(focusField: false)
        }
        scannerView.setState(.scanning)
        auth.evaluate(reason: reason, allowPasswordFallback: false) { [weak self] outcome in
            // Ignore results from an evaluation that was cancelled or replaced (e.g. the window re-locked meanwhile).
            guard let self, self.activeAuthenticator === auth else { return }
            self.evaluationInFlight = false
            self.activeAuthenticator = nil
            switch outcome {
            case .matched:
                self.scannerView.setState(.matched)
                onUnlocked()
            case .fallbackRequested, .unavailable:
                self.scannerView.setState(.fallbackPassword)
                self.switchToPasswordMode(focusField: true)
            case .failed(let msg):
                self.scannerView.setState(.failed(msg))
            case .cancelled:
                self.scannerView.setState(.idle)
            }
        }
    }

    @objc func submitInlinePassword() {
        let entered = passwordField.stringValue
        guard !entered.isEmpty else {
            shakePasswordField()
            return
        }
        if passwordVerifier(entered) {
            passwordField.stringValue = ""
            cancelPendingAuthentication()
            scannerView.setState(.matched)
            pendingUnlockHandler?()
        } else {
            shakePasswordField()
            passwordField.selectText(nil)
        }
    }

    private func shakePasswordField() {
        guard !MotionPreference.reduced, let l = passwordField.layer else {
            NSSound.beep()
            return
        }
        let anim = CAKeyframeAnimation(keyPath: "transform.translation.x")
        anim.timingFunction = CAMediaTimingFunction(name: .easeOut)
        anim.duration = 0.36
        anim.values = [0, -10, 10, -7, 7, -4, 4, 0]
        l.add(anim, forKey: "sxLockPwShake")
    }

    func control(_ control: NSControl, textView: NSTextView, doCommandBy commandSelector: Selector) -> Bool {
        if commandSelector == #selector(NSResponder.cancelOperation(_:)) {
            let auth = authenticatorFactory()
            if auth.canEvaluateBiometricsOrWatch {
                switchToBiometricMode()
                if let handler = pendingUnlockHandler {
                    beginBiometricUnlock(reason: pendingReason, onUnlocked: handler)
                }
                return true
            }
        }
        return false
    }

    // Takes keyboard focus from the page while locked and swallows input that would otherwise reach it.
    override var acceptsFirstResponder: Bool { !isHidden }
    override func keyDown(with event: NSEvent) {}
    override func keyUp(with event: NSEvent) {}
    override func mouseDown(with event: NSEvent) {}
    override func rightMouseDown(with event: NSEvent) {}
    override func otherMouseDown(with event: NSEvent) {}
    override func scrollWheel(with event: NSEvent) {}
    override func magnify(with event: NSEvent) {}
    override func menu(for event: NSEvent) -> NSMenu? { nil }
}

// MARK: - Exact macOS 27.3 Safari Full-Width `43 pt` Sliding Find Banner (`⌘F` / `⌘G` / `⌘⇧G`)

private final class PageFindBarView: NSView, NSSearchFieldDelegate {
    var onSearchChanged: ((String) -> Void)?
    var onFindNext: (() -> Void)?
    var onFindPrevious: (() -> Void)?
    var onDismiss: (() -> Void)?

    var queryText: String { searchField.stringValue }
    var slideContentLayer: CALayer? { slideHost.layer }

    private let slideHost = NSView()
    private let blurView = NSVisualEffectView()
    private let bgTintView = NSView()
    private let topHairline = NSView()
    private let bottomHairline = NSView()
    private let controlsRow = NSView()
    private let matchPopup = NSPopUpButton(frame: .zero, pullsDown: false)
    private let searchField = NSSearchField()
    private let navSegmented = NSSegmentedControl()
    private let doneBtn = NSButton(title: "Done", target: nil, action: nil)

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.masksToBounds = true

        slideHost.translatesAutoresizingMaskIntoConstraints = false
        slideHost.wantsLayer = true
        addSubview(slideHost)
        NSLayoutConstraint.activate([
            slideHost.leadingAnchor.constraint(equalTo: leadingAnchor),
            slideHost.trailingAnchor.constraint(equalTo: trailingAnchor),
            slideHost.bottomAnchor.constraint(equalTo: bottomAnchor),
            slideHost.heightAnchor.constraint(equalToConstant: SafariMetrics.findBannerHeight)
        ])

        blurView.translatesAutoresizingMaskIntoConstraints = false
        blurView.material = .headerView
        blurView.blendingMode = .withinWindow
        blurView.state = .active
        slideHost.addSubview(blurView)

        bgTintView.translatesAutoresizingMaskIntoConstraints = false
        bgTintView.wantsLayer = true
        slideHost.addSubview(bgTintView)

        topHairline.translatesAutoresizingMaskIntoConstraints = false
        topHairline.wantsLayer = true
        slideHost.addSubview(topHairline)

        bottomHairline.translatesAutoresizingMaskIntoConstraints = false
        bottomHairline.wantsLayer = true
        slideHost.addSubview(bottomHairline)

        controlsRow.translatesAutoresizingMaskIntoConstraints = false
        slideHost.addSubview(controlsRow)

        // Exact macOS 27.3 Safari FindBanner controls (`compact_3tabs_findbar.json`):
        // [Contains/Begins with 102×22] + [Search Field up to 482×22] + [< | > 40×24] + [Done 54×24]
        matchPopup.translatesAutoresizingMaskIntoConstraints = false
        matchPopup.controlSize = .small
        matchPopup.font = NSFont.systemFont(ofSize: 12.0)
        matchPopup.addItems(withTitles: ["Contains", "Starts With"])
        matchPopup.selectItem(at: 0)
        controlsRow.addSubview(matchPopup)

        searchField.translatesAutoresizingMaskIntoConstraints = false
        searchField.controlSize = .small
        searchField.font = NSFont.systemFont(ofSize: 12.5)
        searchField.placeholderString = "Search"
        searchField.sendsSearchStringImmediately = true
        searchField.delegate = self
        controlsRow.addSubview(searchField)

        navSegmented.translatesAutoresizingMaskIntoConstraints = false
        navSegmented.segmentCount = 2
        navSegmented.trackingMode = .momentary
        navSegmented.segmentStyle = .rounded
        navSegmented.controlSize = .small
        navSegmented.setImage(AssetLoader.shared.symbol(named: "chevron.left", pointSize: 10.5, weight: .semibold), forSegment: 0)
        navSegmented.setImage(AssetLoader.shared.symbol(named: "chevron.right", pointSize: 10.5, weight: .semibold), forSegment: 1)
        navSegmented.setWidth(20, forSegment: 0)
        navSegmented.setWidth(20, forSegment: 1)
        navSegmented.setToolTip("Previous Match (⇧⌘G)", forSegment: 0)
        navSegmented.setToolTip("Next Match (⌘G)", forSegment: 1)
        navSegmented.target = self
        navSegmented.action = #selector(segmentedClicked(_:))
        controlsRow.addSubview(navSegmented)

        doneBtn.translatesAutoresizingMaskIntoConstraints = false
        doneBtn.bezelStyle = .rounded
        doneBtn.controlSize = .small
        doneBtn.font = NSFont.systemFont(ofSize: 12.0, weight: .medium)
        doneBtn.title = "Done"
        doneBtn.toolTip = "Done (Esc)"
        doneBtn.target = self
        doneBtn.action = #selector(closeClicked)
        controlsRow.addSubview(doneBtn)

        let searchPrefW = searchField.widthAnchor.constraint(equalToConstant: 482)
        searchPrefW.priority = .init(740)

        NSLayoutConstraint.activate([
            blurView.leadingAnchor.constraint(equalTo: slideHost.leadingAnchor),
            blurView.trailingAnchor.constraint(equalTo: slideHost.trailingAnchor),
            blurView.topAnchor.constraint(equalTo: slideHost.topAnchor),
            blurView.bottomAnchor.constraint(equalTo: slideHost.bottomAnchor),

            bgTintView.leadingAnchor.constraint(equalTo: slideHost.leadingAnchor),
            bgTintView.trailingAnchor.constraint(equalTo: slideHost.trailingAnchor),
            bgTintView.topAnchor.constraint(equalTo: slideHost.topAnchor),
            bgTintView.bottomAnchor.constraint(equalTo: slideHost.bottomAnchor),

            topHairline.leadingAnchor.constraint(equalTo: slideHost.leadingAnchor),
            topHairline.trailingAnchor.constraint(equalTo: slideHost.trailingAnchor),
            topHairline.topAnchor.constraint(equalTo: slideHost.topAnchor),
            topHairline.heightAnchor.constraint(equalToConstant: 0.5),

            bottomHairline.leadingAnchor.constraint(equalTo: slideHost.leadingAnchor),
            bottomHairline.trailingAnchor.constraint(equalTo: slideHost.trailingAnchor),
            bottomHairline.bottomAnchor.constraint(equalTo: slideHost.bottomAnchor),
            bottomHairline.heightAnchor.constraint(equalToConstant: 0.5),

            controlsRow.centerXAnchor.constraint(equalTo: slideHost.centerXAnchor),
            controlsRow.centerYAnchor.constraint(equalTo: slideHost.centerYAnchor),
            controlsRow.leadingAnchor.constraint(greaterThanOrEqualTo: slideHost.leadingAnchor, constant: 16),
            controlsRow.trailingAnchor.constraint(lessThanOrEqualTo: slideHost.trailingAnchor, constant: -16),
            controlsRow.heightAnchor.constraint(equalToConstant: 28),

            matchPopup.leadingAnchor.constraint(equalTo: controlsRow.leadingAnchor),
            matchPopup.centerYAnchor.constraint(equalTo: controlsRow.centerYAnchor),
            matchPopup.widthAnchor.constraint(equalToConstant: 102),

            searchField.leadingAnchor.constraint(equalTo: matchPopup.trailingAnchor, constant: 6),
            searchField.centerYAnchor.constraint(equalTo: controlsRow.centerYAnchor),
            searchField.widthAnchor.constraint(greaterThanOrEqualToConstant: 180),
            searchField.widthAnchor.constraint(lessThanOrEqualToConstant: 482),
            searchPrefW,

            navSegmented.leadingAnchor.constraint(equalTo: searchField.trailingAnchor, constant: 8),
            navSegmented.centerYAnchor.constraint(equalTo: controlsRow.centerYAnchor),

            doneBtn.leadingAnchor.constraint(equalTo: navSegmented.trailingAnchor, constant: 6),
            doneBtn.trailingAnchor.constraint(equalTo: controlsRow.trailingAnchor),
            doneBtn.centerYAnchor.constraint(equalTo: controlsRow.centerYAnchor),
            doneBtn.widthAnchor.constraint(greaterThanOrEqualToConstant: 52)
        ])

        apply(isDark: false)
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

    func prepareSlideIn() {
        slideHost.layer?.removeAnimation(forKey: "findBannerSlide")
        slideHost.layer?.opacity = 0.0
    }

    func animateSlideIn(duration: TimeInterval) {
        guard let layer = slideHost.layer else { return }
        let fade = CABasicAnimation(keyPath: "opacity")
        fade.preferFullRefreshRate()
        fade.fromValue = 0.0
        fade.toValue = 1.0
        fade.duration = duration * 0.75
        fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
        layer.opacity = 1.0
        layer.add(fade, forKey: "findBannerSlide")
    }

    func animateSlideOut(duration: TimeInterval) {
        guard let layer = slideHost.layer else { return }
        let fade = CABasicAnimation(keyPath: "opacity")
        fade.preferFullRefreshRate()
        fade.fromValue = layer.presentation()?.opacity ?? 1.0
        fade.toValue = 0.0
        fade.duration = duration * 0.85
        fade.timingFunction = CAMediaTimingFunction(name: .easeIn)
        layer.opacity = 0.0
        layer.add(fade, forKey: "findBannerSlide")
    }

    func resetSlideTransform() {
        slideHost.layer?.removeAnimation(forKey: "findBannerSlide")
        slideHost.layer?.removeAnimation(forKey: "findBannerSlideY")
        slideHost.layer?.removeAnimation(forKey: "findBannerFade")
        slideHost.layer?.transform = CATransform3DIdentity
        slideHost.layer?.opacity = 1.0
    }

    func focusSearchField() {
        window?.makeFirstResponder(searchField)
        resetSharedEditorAppearance()
        if let editor = searchField.currentEditor() {
            editor.selectedRange = NSRange(location: 0, length: (searchField.stringValue as NSString).length)
        }
    }

    func apply(isDark: Bool) {
        let appearance = NSAppearance(named: isDark ? .darkAqua : .aqua)
        self.appearance = appearance
        blurView.appearance = appearance
        bgTintView.layer?.backgroundColor = isDark
            ? NSColor(srgbRed: 0.145, green: 0.145, blue: 0.155, alpha: 0.86).cgColor
            : NSColor(srgbRed: 0.990, green: 0.992, blue: 0.996, alpha: 0.90).cgColor
        topHairline.layer?.backgroundColor = isDark
            ? NSColor.white.withAlphaComponent(0.10).cgColor
            : NSColor.black.withAlphaComponent(0.08).cgColor
        bottomHairline.layer?.backgroundColor = isDark
            ? NSColor.white.withAlphaComponent(0.14).cgColor
            : NSColor.black.withAlphaComponent(0.12).cgColor
    }

    func controlTextDidChange(_ obj: Notification) {
        onSearchChanged?(searchField.stringValue)
    }

    /// The window's shared field editor may still carry another field's appearance (the address pill sets dark
    /// aqua on it); text drawn with it was white on this light field.
    func controlTextDidBeginEditing(_ obj: Notification) {
        resetSharedEditorAppearance()
    }

    private func resetSharedEditorAppearance() {
        guard let editor = searchField.currentEditor() as? NSTextView else { return }
        editor.appearance = nil
        editor.insertionPointColor = .textInsertionPointColor
        editor.selectedTextAttributes = [
            .backgroundColor: NSColor.selectedTextBackgroundColor,
            .foregroundColor: NSColor.selectedTextColor
        ]
    }

    func control(_ control: NSControl, textView: NSTextView, doCommandBy commandSelector: Selector) -> Bool {
        if commandSelector == #selector(NSResponder.insertNewline(_:)) {
            let shift = NSApp.currentEvent?.modifierFlags.contains(.shift) ?? false
            if shift { onFindPrevious?() } else { onFindNext?() }
            return true
        }
        if commandSelector == #selector(NSResponder.cancelOperation(_:)) {
            onDismiss?()
            return true
        }
        return false
    }

    @objc private func segmentedClicked(_ sender: NSSegmentedControl) {
        if sender.selectedSegment == 0 {
            onFindPrevious?()
        } else {
            onFindNext?()
        }
    }
    @objc private func closeClicked() { onDismiss?() }
}

private final class ToolbarWindowDragView: NSView {
    override func mouseDown(with event: NSEvent) {
        window?.performDrag(with: event)
    }
}

private final class OpaqueTabOccluderView: NSView {
    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        syncBackgroundColor()
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    override var isOpaque: Bool { true }

    override func viewDidChangeEffectiveAppearance() {
        super.viewDidChangeEffectiveAppearance()
        syncBackgroundColor()
    }

    private func syncBackgroundColor() {
        effectiveAppearance.performAsCurrentDrawingAppearance {
            layer?.backgroundColor = NSColor.windowBackgroundColor.cgColor
        }
        needsDisplay = true
    }

    override func draw(_ dirtyRect: NSRect) {
        NSColor.windowBackgroundColor.setFill()
        dirtyRect.fill()
    }
}

private final class WebContentHostView: NSView {
    /// Opaque barrier sitting directly below the active tab (and above all warm background tabs)
    /// so inactive live tabs never bleed through during overscroll, transparency, or native pages.
    private let occluderView = OpaqueTabOccluderView()
    private weak var activeTabView: NSView?

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        clipsToBounds = true
        occluderView.autoresizingMask = [.width, .height]
        addSubview(occluderView)
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    /// HTML fullscreen exit: tabs sit at their final windowed rect inside the still full-screen window, so Chromium
    /// lays out at the windowed size before the zoom and the final window resize changes nothing in Chromium.
    var pinnedContentRect: NSRect? {
        didSet { if pinnedContentRect != oldValue { syncChildFrames() } }
    }

    /// The frame tab content views get.
    var contentFrame: NSRect { pinnedContentRect ?? bounds }

    override func layout() {
        super.layout()
        syncChildFrames()
    }

    override func setFrameSize(_ newSize: NSSize) {
        super.setFrameSize(newSize)
        syncChildFrames()
    }

    override func didAddSubview(_ subview: NSView) {
        super.didAddSubview(subview)
        if subview !== occluderView {
            subview.frame = contentFrame
            // Keep newly attached background tabs below the occluder and active tab.
            if subview !== activeTabView {
                orderActiveTabFrontmost(activeTabView)
            }
        }
    }

    /// Orders all inactive tabs at the bottom, `occluderView` directly above them, and `activeView`
    /// (when non-nil) frontmost on top.
    func orderActiveTabFrontmost(_ activeView: NSView?) {
        activeTabView = activeView
        if occluderView.superview !== self {
            addSubview(occluderView)
        }
        let target = contentFrame
        if target.width > 1, target.height > 1, !NSEqualRects(occluderView.frame, target) {
            occluderView.frame = target
        }
        final class ZOrderContext {
            let active: NSView?
            let occluder: NSView
            init(active: NSView?, occluder: NSView) {
                self.active = active
                self.occluder = occluder
            }
            func rank(_ v: NSView) -> Int {
                if let active, v === active { return 2 }
                if v === occluder { return 1 }
                return 0
            }
        }
        let ctx = ZOrderContext(active: activeView, occluder: occluderView)
        let unmanaged = Unmanaged.passRetained(ctx)
        defer { unmanaged.release() }
        sortSubviews({ v1, v2, raw in
            let c = Unmanaged<ZOrderContext>.fromOpaque(raw!).takeUnretainedValue()
            let r1 = c.rank(v1)
            let r2 = c.rank(v2)
            if r1 == r2 { return .orderedSame }
            return r1 < r2 ? .orderedAscending : .orderedDescending
        }, context: unmanaged.toOpaque())
    }

    func visibleTabViewsExcludingOccluder() -> [NSView] {
        subviews.filter { $0 !== occluderView && !$0.isHidden }
    }

    func visibleTabViewsAboveOccluder() -> [NSView] {
        guard let idx = subviews.firstIndex(where: { $0 === occluderView }) else {
            return subviews.filter { !$0.isHidden }
        }
        return subviews.dropFirst(idx + 1).filter { !$0.isHidden }
    }

    /// Resizes warm background tabs once after a live window drag-resize finishes so switching back
    /// to them after a resize requires zero layout catch-up.
    func syncAllWarmChildFrames() {
        let target = contentFrame
        guard target.width > 1, target.height > 1 else { return }
        for subview in subviews {
            if !NSEqualRects(subview.frame, target) {
                subview.frame = target
            }
        }
    }

    private func syncChildFrames() {
        let target = contentFrame
        guard target.width > 1, target.height > 1 else { return }
        if !NSEqualRects(occluderView.frame, target) {
            occluderView.frame = target
        }
        if inLiveResize {
            // During live window drag-resize, resize only the active tab at 120 Hz and defer
            // warm background tabs until `windowDidEndLiveResize`.
            if let active = activeTabView, !NSEqualRects(active.frame, target) {
                active.frame = target
            }
            return
        }
        for subview in subviews where subview !== occluderView {
            if !NSEqualRects(subview.frame, target) {
                subview.frame = target
            }
        }
    }
}

/// One link of the toolbar chain: a view (or layout guide) with its leading/trailing anchors.
private struct ToolbarChainNode {
    let key: ObjectIdentifier
    let leading: NSLayoutXAxisAnchor
    let trailing: NSLayoutXAxisAnchor
}

// MARK: - Debug hooks for automated checks (SAFARIUM_FREEZE_DEBUG only, see AppDelegate)

extension SafariWindowController {
    func debugCloseActiveTab() {
        closeTab(at: activeTabIndex)
    }

    func debugNavigateActiveTab(to urlString: String) {
        guard let url = URL(string: urlString) else { return }
        navigateActiveTab(to: url)
    }

    func debugTabSummary() -> [[String: Any]] {
        tabs.enumerated().map { idx, t in
            [
                "index": idx,
                "title": t.title,
                "url": t.currentURL?.absoluteString ?? "",
                "active": idx == activeTabIndex,
                "warm": t.isSurfaceWarm,
                "warmPool": warmBackgroundTabIDs.contains(t.tabID)
            ]
        }
    }

    func debugSetActivePillHovered(_ hovered: Bool) {
        tabAddressBar.debugSetActivePillHovered(hovered)
    }

    func debugRunJS(_ js: String) {
        activeTab?.executeJavaScript(js)
    }

    func debugRefreshCurrentFrame() {
        activeTab?.refreshCurrentFrame { _, _ in }
    }

    func debugShowPopover(spec: String) {
        if spec == "close" {
            addressBarPopover.close(animated: true)
            return
        }
        if spec == "close-now" {
            addressBarPopover.close(animated: false)
            return
        }
        let isDark = spec.hasPrefix("dark:")
        let query = spec.contains(":") ? String(spec.split(separator: ":", maxSplits: 1).last ?? "") : spec
        guard let win = window else { return }
        let sampleTabs: [AddressBarPopoverController.OpenTabInfo] = [
            .init(id: "tab-gh-pulls", title: "GitHub — Pull Requests", url: URL(string: "https://github.com/pulls")!, favicon: nil, isActive: false, isStartPage: false),
            .init(id: "tab-gl-ci", title: "GitLab CI Pipelines", url: URL(string: "https://gitlab.com")!, favicon: nil, isActive: false, isStartPage: false)
        ]
        addressBarPopover.show(
            below: tabAddressBar,
            in: win,
            query: query,
            isDark: isDark,
            isPrivate: isPrivate,
            recentGroups: [],
            openTabs: sampleTabs,
            activeDomain: ""
        )
    }

    func debugOpenExtensionPopup(extensionID: String) {
        guard let item = engine.installedExtensions().first(where: { $0.id == extensionID }) else { return }
        let systemIsDark = NSApp.effectiveAppearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua
        extensionPopoverController.toggleExtensionPopup(
            for: item,
            relativeTo: tabAddressBar,
            isDark: systemIsDark
        ) { [weak self] width, height, host in
            guard let self else { return nil }
            return self.engine.createExtensionPopupView(
                forExtensionID: item.id,
                width: width,
                height: height,
                parentView: host,
                isPrivate: self.isPrivate
            )
        }
    }
}

// MARK: - AI gate access (AI/AIGate.swift)

extension SafariWindowController {
    /// Tabs in order, and which one is active. Locked private windows report nothing.
    var aiTabs: [BrowserTabEngine] { isPrivateWindowLocked ? [] : tabs }
    var aiActiveTabID: String? { aiTabs.indices.contains(activeTabIndex) ? aiTabs[activeTabIndex].tabID : nil }
    var aiIsLocked: Bool { isPrivateWindowLocked }

    func aiSelectTab(id: String) -> Bool {
        guard let i = tabs.firstIndex(where: { $0.tabID == id }) else { return false }
        if i != activeTabIndex { selectTab(at: i) }
        return true
    }

    func aiCloseTab(id: String) -> Bool {
        guard let i = tabs.firstIndex(where: { $0.tabID == id }) else { return false }
        closeTab(at: i)
        return true
    }

    @discardableResult
    func aiOpenTab(url: URL, activate: Bool) -> BrowserTabEngine {
        createNewTab(url: url, activate: activate)
    }

    /// Same path as typing in the address bar (HTTP warning, HTTPS upgrade, native pages).
    func aiNavigate(tabID: String, to url: URL) -> Bool {
        guard let i = tabs.firstIndex(where: { $0.tabID == tabID }) else { return false }
        if i != activeTabIndex { selectTab(at: i) }
        navigateActiveTab(to: url)
        return true
    }
}
