import AppKit
import QuartzCore

/// Exact 1:1 macOS 27.3 Safari GPU-Camera Tab Overview Grid ported from Safarium's proven 120Hz camera engine:
/// - Single `gridCanvasView.layer.transform` (`CATransform3D`) maps the active card's snapshot rect (below its 25pt header)
///   pixel-for-pixel onto `fullPageRect` at `progress = 0` and smoothly into its grid slot at `progress = 1`
/// - Zero CPU redraws at 120Hz; SwiftUI-style analytical damped `springZoom` with continuous release velocity handoff
///   and mid-flight finger interruption (`interruptSpringForInteractivePinch`)
/// - 100% edge-to-edge `EdgeToEdgeTopSnapshotView` (zero dark letterbox padding), `#E9E8E8` / `#1C1C1E` backdrop,
///   legible `.darkAqua`/`.aqua` `Search Tabs` pill, `#D6D6D5`/`#2C2C2E` `+` card, zero made-up hover borders
final class TabOverviewView: NSView, NSSearchFieldDelegate {
    struct CardModel {
        let id: String
        let title: String
        let url: URL?
        let favicon: NSImage?
        let snapshot: NSImage?
        let isActive: Bool
        /// Pixel-exact full-resolution copy of the tab's page (preferred over `snapshot` when present), so the card
        /// shows exactly what was on screen and a pinch starts without a jump.
        var frameSurface: IOSurface? = nil
        var frameSize: CGSize = .zero
        /// Live mirror of the tab's web content (active tab only: hidden tabs aren't rendered), drawn over the copy.
        var liveLayer: CALayer? = nil
    }

    var onSelectTab: ((String) -> Void)?
    /// Called asynchronously right after frame 0 of a committed exit zoom starts, so an inactive destination tab
    /// can wake and composite behind the opaque overview backdrop in parallel with the zoom animation.
    var onBeginSelectTab: ((String) -> Void)?
    /// Called during an uncommitted interactive pinch-out over an inactive tab to prewarm its GPU surface
    /// without altering `overviewOpenTarget` (so cancelling the pinch always stays in Tab Overview).
    var onPrewarmTabForPinch: ((String) -> Void)?
    /// Called when an interactive pinch-out into a tab is cancelled so any prewarmed inactive tab is re-hidden.
    var onCancelPinchSelectTab: (() -> Void)?
    /// Called immediately before frame 0 of an exit zoom from the settled grid so non-target background live
    /// mirrors can be quiesced before the GPU scales all cards at 120Hz.
    var onWillBeginExitZoom: ((String) -> Void)?
    var onCloseTab: ((String) -> Void)?
    var onNewTab: (() -> Void)?
    var onDismiss: (() -> Void)?
    var onPresentationStateChanged: ((Bool) -> Void)?

    /// Height of the toolbar + optional Separate Tab Strip trimmed off full-bleed snapshots so overview cards align 1:1.
    var toolbarTopInsetPoints: CGFloat = SafariMetrics.toolbarHeight {
        didSet {
            guard abs(toolbarTopInsetPoints - oldValue) > 0.1 else { return }
            for card in cardViews.values {
                card.setToolbarTopInsetPoints(toolbarTopInsetPoints)
            }
        }
    }

    private(set) var isPresented: Bool = false
    private(set) var transitionProgress: CGFloat = 1.0
    private(set) var zoomRect: NSRect = .zero
    private var backdropLevel: CGFloat = 1.0

    private var zoomCardId: String?
    private weak var zoomTargetCard: TabOverviewCardView?
    private var zoomAnchorInDoc: NSRect = .zero
    /// The zooming card's resting frame. During the zoom the grid scales uniformly and only this card's height
    /// changes, so its picture reveals more (or less) of the page instead of stretching to the window's shape.
    private var zoomCardRestFrame: NSRect = .zero
    private var zoomScrollOrigin: NSPoint = .zero

    private struct SpringZoomState {
        let startRect: NSRect
        let targetRect: NSRect
        let startBackdrop: CGFloat
        let targetBackdrop: CGFloat
        let duration: Double
        let omega: Double
        let zeta: Double
        let velocity: Double
        var elapsed: Double
        var lastTickTime: CFTimeInterval
        let completion: () -> Void
    }
    private var springDisplayLink: CADisplayLink?
    private var springState: SpringZoomState?

    var isTransitioning: Bool { zoomCardId != nil || springDisplayLink != nil }

    private let backdropView = NSView()
    // This strip lives above the page frost and below the controls. Keep the
    // grid's own bounds unchanged so the zoom and hit-test coordinates match.
    private final class ToolbarBackdrop: NSView {
        override func hitTest(_ point: NSPoint) -> NSView? { nil }
    }
    let toolbarBackdrop: NSView = ToolbarBackdrop()

    private func setBackdropOpacity(_ value: CGFloat, toolbarValue: CGFloat? = nil) {
        backdropView.setLayerOpacity(value)
        toolbarBackdrop.setLayerOpacity(toolbarValue ?? value)
    }
    private let scrollView = NSScrollView()
    private let gridCanvasView = FlippedOverviewCanvas()
    private let searchPillContainer = NSView()
    private let searchIconView = NSImageView()
    private let searchField = NSTextField()

    private var cards: [CardModel] = []
    private var cardViews: [String: TabOverviewCardView] = [:]
    private var addCardView: TabOverviewAddCardView?
    private struct ClosingCardAnim {
        let view: TabOverviewCardView
        let baseFrame: NSRect
        var elapsed: Double
        let duration: Double
    }
    private var closingCardAnims: [ClosingCardAnim] = []
    private var reflowFromFrames: [String: NSRect] = [:]
    private var reflowTargetFrames: [String: NSRect] = [:]
    private var reflowAddFromFrame: NSRect? = nil
    private var reflowAddTargetFrame: NSRect? = nil
    private var reflowElapsed: Double = 1.0
    private let reflowDuration: Double = 0.24
    private var reflowLastTick: CFTimeInterval = 0
    private var reflowTargetCanvasHeight: CGFloat? = nil
    private var reflowDisplayLink: CADisplayLink?
    var searchQuery: String = ""
    private var isDarkMode: Bool = false
    var orderedVisibleIDs: [String] = []
    var currentColumnCount: Int = 2
    private var keyboardSelectedIndex: Int = -1

    override var isFlipped: Bool { true }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        setupHierarchy()
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    deinit {
        interactiveLink?.invalidate()
        springDisplayLink?.invalidate()
        springDisplayLink = nil
        reflowDisplayLink?.invalidate()
        reflowDisplayLink = nil
        releaseCachedCards()
    }

    private static func evalEaseOutCubicBezier(_ u: Double) -> CGFloat {
        let clamped = max(0.0, min(1.0, u))
        let x1 = 0.22, y1 = 1.0, x2 = 0.36, y2 = 1.0
        var s = clamped
        for _ in 0..<5 {
            let inv = 1.0 - s
            let bx = 3.0 * inv * inv * s * x1 + 3.0 * inv * s * s * x2 + s * s * s
            let dx = 3.0 * inv * inv * x1 + 6.0 * inv * s * (x2 - x1) + 3.0 * s * s * (1.0 - x2)
            if abs(dx) < 1e-6 { break }
            s = max(0.0, min(1.0, s - (bx - clamped) / dx))
        }
        let inv = 1.0 - s
        return CGFloat(3.0 * inv * inv * s * y1 + 3.0 * inv * s * s * y2 + s * s * s)
    }

    private func stopReflowAnimation(snapToTargets: Bool) {
        reflowDisplayLink?.invalidate()
        reflowDisplayLink = nil
        reflowLastTick = 0
        for item in closingCardAnims {
            item.view.setSnapshot(nil)
            item.view.removeFromSuperview()
        }
        closingCardAnims.removeAll()
        if snapToTargets {
            for (id, target) in reflowTargetFrames {
                cardViews[id]?.frame = target
            }
            if let addTarget = reflowAddTargetFrame {
                addCardView?.frame = addTarget
            }
            if let h = reflowTargetCanvasHeight {
                gridCanvasView.frame.size.height = h
            }
        }
        reflowFromFrames.removeAll()
        reflowTargetFrames.removeAll()
        reflowAddFromFrame = nil
        reflowAddTargetFrame = nil
        reflowTargetCanvasHeight = nil
        reflowElapsed = reflowDuration
    }

    /// Releases all card views, snapshot references, and GPU layer textures when overview is closed.
    func releaseCachedCards() {
        stopReflowAnimation(snapToTargets: false)
        for card in cardViews.values {
            card.setSnapshot(nil)
            card.removeFromSuperview()
        }
        for sub in gridCanvasView.subviews {
            sub.removeFromSuperview()
        }
        cardViews.removeAll()
        cards.removeAll()
        orderedVisibleIDs.removeAll()
        addCardView = nil
        zoomTargetCard = nil
        zoomCardId = nil
    }

    private func setupHierarchy() {
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.masksToBounds = true
        isHidden = true

        toolbarBackdrop.translatesAutoresizingMaskIntoConstraints = false
        toolbarBackdrop.wantsLayer = true
        toolbarBackdrop.isHidden = true
        backdropView.translatesAutoresizingMaskIntoConstraints = false
        backdropView.wantsLayer = true
        addSubview(backdropView)

        scrollView.translatesAutoresizingMaskIntoConstraints = false
        scrollView.drawsBackground = false
        scrollView.hasVerticalScroller = true
        scrollView.scrollerStyle = .overlay
        scrollView.wantsLayer = true
        addSubview(scrollView)

        gridCanvasView.wantsLayer = true
        scrollView.documentView = gridCanvasView

        // Top-right `Search Tabs` rounded pill (exact Safari 27.3 AX: 182 × 26 pt, r = 13 pt, y = 58 = 6 pt below 52 pt toolbar, 9 pt from right)
        searchPillContainer.translatesAutoresizingMaskIntoConstraints = false
        searchPillContainer.wantsLayer = true
        searchPillContainer.layer?.cornerRadius = 13.0
        searchPillContainer.layer?.cornerCurve = .continuous
        searchPillContainer.layer?.borderWidth = 0.5
        addSubview(searchPillContainer)

        searchIconView.translatesAutoresizingMaskIntoConstraints = false
        searchIconView.image = AssetLoader.shared.symbol(named: "magnifyingglass", pointSize: 11.5, weight: .medium)
        searchPillContainer.addSubview(searchIconView)

        searchField.translatesAutoresizingMaskIntoConstraints = false
        searchField.isBordered = false
        searchField.drawsBackground = false
        searchField.focusRingType = .none
        searchField.font = NSFont.systemFont(ofSize: 12.0, weight: .regular)
        searchField.delegate = self
        searchPillContainer.addSubview(searchField)

        NSLayoutConstraint.activate([
            backdropView.leadingAnchor.constraint(equalTo: leadingAnchor),
            backdropView.trailingAnchor.constraint(equalTo: trailingAnchor),
            backdropView.topAnchor.constraint(equalTo: topAnchor),
            backdropView.bottomAnchor.constraint(equalTo: bottomAnchor),

            scrollView.leadingAnchor.constraint(equalTo: leadingAnchor),
            scrollView.trailingAnchor.constraint(equalTo: trailingAnchor),
            scrollView.topAnchor.constraint(equalTo: topAnchor),
            scrollView.bottomAnchor.constraint(equalTo: bottomAnchor),

            searchPillContainer.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -9),
            searchPillContainer.topAnchor.constraint(equalTo: topAnchor, constant: 8),
            searchPillContainer.widthAnchor.constraint(equalToConstant: 182),
            searchPillContainer.heightAnchor.constraint(equalToConstant: 26),

            searchIconView.leadingAnchor.constraint(equalTo: searchPillContainer.leadingAnchor, constant: 8),
            searchIconView.centerYAnchor.constraint(equalTo: searchPillContainer.centerYAnchor),
            searchIconView.widthAnchor.constraint(equalToConstant: 13),
            searchIconView.heightAnchor.constraint(equalToConstant: 13),

            searchField.leadingAnchor.constraint(equalTo: searchIconView.trailingAnchor, constant: 5),
            searchField.trailingAnchor.constraint(equalTo: searchPillContainer.trailingAnchor, constant: -8),
            searchField.centerYAnchor.constraint(equalTo: searchPillContainer.centerYAnchor)
        ])

        applyThemeStyle()
    }

    func apply(theme: AdaptiveChromeTheme) {
        self.isDarkMode = theme.prefersLightInk
        applyThemeStyle()
        for card in cardViews.values {
            card.applyDarkMode(isDarkMode)
        }
        addCardView?.applyDarkMode(isDarkMode)
    }

    private func applyThemeStyle() {
        // Exact macOS 27.3 Safari Tab Overview backdrop (`ov_settled_6tabs_2x`: RGB 228,228,228 = #E4E4E4 light, #1C1C1E dark).
        backdropView.layer?.backgroundColor = isDarkMode
            ? NSColor(srgbRed: 0.11, green: 0.11, blue: 0.118, alpha: 1.0).cgColor
            : NSColor(srgbRed: 0.894, green: 0.894, blue: 0.894, alpha: 1.0).cgColor

        toolbarBackdrop.layer?.backgroundColor = backdropView.layer?.backgroundColor
        searchPillContainer.appearance = NSAppearance(named: isDarkMode ? .darkAqua : .aqua)
        searchPillContainer.layer?.backgroundColor = isDarkMode
            ? NSColor.white.withAlphaComponent(0.14).cgColor
            : NSColor(srgbRed: 0.988, green: 0.988, blue: 0.988, alpha: 1.0).cgColor
        searchPillContainer.layer?.borderColor = isDarkMode
            ? NSColor.white.withAlphaComponent(0.18).cgColor
            : NSColor.black.withAlphaComponent(0.14).cgColor
        searchIconView.contentTintColor = isDarkMode
            ? NSColor.white.withAlphaComponent(0.75)
            : NSColor.black.withAlphaComponent(0.45)
        searchField.textColor = isDarkMode ? .white : .black
        searchField.placeholderAttributedString = NSAttributedString(
            string: "Search Tabs",
            attributes: [
                .font: NSFont.systemFont(ofSize: 12.0, weight: .regular),
                .foregroundColor: isDarkMode
                    ? NSColor.white.withAlphaComponent(0.62)
                    : NSColor.black.withAlphaComponent(0.44)
            ]
        )
    }

    func update(cards: [CardModel], animated: Bool = false) {
        guard animated, !MotionPreference.reduced, !isHidden, !isTransitioning, !cardViews.isEmpty else {
            self.cards = cards
            rebuildGrid()
            return
        }

        var currentFrames: [String: NSRect] = [:]
        for (id, view) in cardViews {
            currentFrames[id] = view.frame
        }
        let currentAddFrame = addCardView?.frame

        self.cards = cards
        let q = searchQuery.trimmingCharacters(in: .whitespacesAndNewlines)
        let visibleCards = q.isEmpty
            ? cards
            : cards.filter {
                $0.title.localizedCaseInsensitiveContains(q) ||
                ($0.url?.absoluteString.localizedCaseInsensitiveContains(q) ?? false)
            }
        let visibleIDSet = Set(visibleCards.map(\.id))
        let allowClose = cards.count > 1

        CATransaction.begin()
        CATransaction.setDisableActions(true)

        let existingIDs = Array(cardViews.keys)
        for id in existingIDs where !visibleIDSet.contains(id) {
            if let removedView = cardViews.removeValue(forKey: id) {
                removedView.setLiveLayer(nil)
                removedView.isClosingGhost = true
                removedView.layer?.zPosition = -1
                closingCardAnims.append(ClosingCardAnim(
                    view: removedView,
                    baseFrame: removedView.frame,
                    elapsed: 0,
                    duration: 0.18
                ))
            }
        }

        for model in visibleCards {
            if let existing = cardViews[model.id] {
                existing.setCanCloseCard(allowClose)
                existing.updateTitle(model.title, url: model.url)
                if !existing.hasLiveLayer {
                    if let surface = model.frameSurface, model.frameSize.width > 1 {
                        existing.setFrameSurface(surface, size: model.frameSize)
                    } else if let snap = model.snapshot {
                        existing.setSnapshot(snap)
                    }
                }
                existing.layer?.zPosition = 0
            } else {
                let card = makeCardView(for: model, allowClose: allowClose)
                gridCanvasView.addSubview(card)
                cardViews[model.id] = card
            }
        }

        if q.isEmpty {
            if addCardView == nil {
                let addCard = TabOverviewAddCardView(isDarkMode: isDarkMode) { [weak self] in
                    self?.onNewTab?()
                }
                gridCanvasView.addSubview(addCard)
                self.addCardView = addCard
            }
        } else {
            addCardView?.removeFromSuperview()
            addCardView = nil
        }

        let prevCanvasH = gridCanvasView.frame.height
        layoutGridCards()
        let newCanvasH = gridCanvasView.frame.height
        if newCanvasH > prevCanvasH {
            gridCanvasView.frame.size.height = newCanvasH
            reflowTargetCanvasHeight = nil
        } else {
            gridCanvasView.frame.size.height = prevCanvasH
            reflowTargetCanvasHeight = newCanvasH
        }

        reflowFromFrames.removeAll()
        reflowTargetFrames.removeAll()
        for id in orderedVisibleIDs {
            guard let view = cardViews[id] else { continue }
            let target = view.frame
            let start = currentFrames[id] ?? target
            reflowFromFrames[id] = start
            reflowTargetFrames[id] = target
            view.frame = start
        }
        if let addView = addCardView {
            let target = addView.frame
            let start = currentAddFrame ?? target
            reflowAddFromFrame = start
            reflowAddTargetFrame = target
            addView.frame = start
        } else {
            reflowAddFromFrame = nil
            reflowAddTargetFrame = nil
        }
        CATransaction.commit()

        reflowElapsed = 0
        reflowLastTick = 0
        if reflowDisplayLink == nil {
            let link = displayLink(target: self, selector: #selector(handleReflowDisplayLink(_:)))
            link.preferFullRefreshRate()
            link.add(to: .main, forMode: .common)
            link.add(to: .main, forMode: .eventTracking)
            reflowDisplayLink = link
        }
    }

    @objc private func handleReflowDisplayLink(_ link: CADisplayLink) {
        let now = CACurrentMediaTime()
        let dt: Double
        if reflowLastTick == 0 {
            let nominal = link.targetTimestamp > link.timestamp ? (link.targetTimestamp - link.timestamp) : (1.0 / 120.0)
            dt = max(0.004, min(1.0 / 60.0, nominal))
        } else {
            dt = max(0.001, min(1.0 / 30.0, now - reflowLastTick))
        }
        reflowLastTick = now
        reflowElapsed = min(reflowDuration, reflowElapsed + dt)
        let reflowU = reflowElapsed / max(0.001, reflowDuration)
        let f = Self.evalEaseOutCubicBezier(reflowU)

        CATransaction.begin()
        CATransaction.setDisableActions(true)

        for (id, target) in reflowTargetFrames {
            guard let view = cardViews[id] else { continue }
            let from = reflowFromFrames[id] ?? target
            view.frame = NSRect(
                x: from.minX + (target.minX - from.minX) * f,
                y: from.minY + (target.minY - from.minY) * f,
                width: from.width + (target.width - from.width) * f,
                height: from.height + (target.height - from.height) * f
            )
        }
        if let addView = addCardView, let target = reflowAddTargetFrame {
            let from = reflowAddFromFrame ?? target
            addView.frame = NSRect(
                x: from.minX + (target.minX - from.minX) * f,
                y: from.minY + (target.minY - from.minY) * f,
                width: from.width + (target.width - from.width) * f,
                height: from.height + (target.height - from.height) * f
            )
        }

        var idx = closingCardAnims.count - 1
        while idx >= 0 {
            closingCardAnims[idx].elapsed += dt
            let item = closingCardAnims[idx]
            let u = min(1.0, item.elapsed / max(0.001, item.duration))
            if u >= 1.0 {
                item.view.setSnapshot(nil)
                item.view.removeFromSuperview()
                closingCardAnims.remove(at: idx)
            } else {
                let ease = Self.evalEaseOutCubicBezier(u)
                let scale = 1.0 - 0.12 * ease
                let w = item.baseFrame.width * scale
                let h = item.baseFrame.height * scale
                item.view.frame = NSRect(
                    x: item.baseFrame.midX - w * 0.5,
                    y: item.baseFrame.midY - h * 0.5,
                    width: w,
                    height: h
                )
                item.view.setLayerOpacity(1.0 - ease)
            }
            idx -= 1
        }

        let reflowDone = reflowElapsed >= reflowDuration - 1e-5
        if reflowDone, let targetH = reflowTargetCanvasHeight {
            gridCanvasView.frame.size.height = targetH
            reflowTargetCanvasHeight = nil
        }
        CATransaction.commit()

        if reflowDone && closingCardAnims.isEmpty {
            stopReflowAnimation(snapToTargets: false)
        }
    }

    func updateSnapshot(_ image: NSImage?, forTabID id: String) {
        if let idx = cards.firstIndex(where: { $0.id == id }) {
            let old = cards[idx]
            // Clear stale frameSurface when a fresher snapshot arrives so any later rebuild never reverts to an old IOSurface.
            let keepSurface = (image == nil)
            cards[idx] = CardModel(
                id: old.id,
                title: old.title,
                url: old.url,
                favicon: old.favicon,
                snapshot: image,
                isActive: old.isActive,
                frameSurface: keepSurface ? old.frameSurface : nil,
                frameSize: keepSurface ? old.frameSize : .zero,
                liveLayer: old.liveLayer
            )
        }
        cardViews[id]?.setSnapshot(image)
    }

    /// Replaces a card's picture with the tab's exact frame copy.
    func updateFrameSurface(_ surface: IOSurface, size: CGSize, forTabID id: String) {
        if let idx = cards.firstIndex(where: { $0.id == id }) {
            cards[idx].frameSurface = surface
            cards[idx].frameSize = size
        }
        cardViews[id]?.setFrameSurface(surface, size: size)
    }

    /// Keeps an active card's live GPU mirror container sized to the current window bounds during live resize.
    func updateLiveLayerSize(_ size: CGSize, forTabID id: String) {
        guard size.width > 1, size.height > 1 else { return }
        cardViews[id]?.updateLiveLayerSize(size)
    }

    /// Attaches or refreshes a live `CALayerHost` GPU mirror on a card (used for all visible overview tabs).
    func updateLiveLayer(_ layer: CALayer?, forTabID id: String) {
        if let idx = cards.firstIndex(where: { $0.id == id }) {
            cards[idx].liveLayer = layer
        }
        cardViews[id]?.setLiveLayer(layer)
    }

    /// Returns whether a card already displays an active live GPU mirror layer.
    func hasLiveLayer(forTabID id: String) -> Bool {
        cardViews[id]?.hasLiveLayer ?? false
    }

    /// Detaches live remote `CALayerHost` mirrors from every card except `keepingTabID` while leaving their
    /// static `IOSurface`/`CGImage` thumbnails intact so exit pinches and zoom springs never scale 6+ live
    /// Chromium GPU surfaces simultaneously.
    func detachNonTargetLiveLayers(keepingTabID targetID: String?) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        for (id, card) in cardViews where id != targetID && card.hasLiveLayer {
            card.setLiveLayer(nil)
        }
        CATransaction.commit()
    }

    /// Updates a card's header title/metadata live (e.g. background tab finishing navigation while overview is open).
    func updateCardMetadata(title: String, url: URL?, favicon: NSImage?, forTabID id: String) {
        if let idx = cards.firstIndex(where: { $0.id == id }) {
            let old = cards[idx]
            cards[idx] = CardModel(
                id: old.id,
                title: title,
                url: url,
                favicon: favicon ?? old.favicon,
                snapshot: old.snapshot,
                isActive: old.isActive,
                frameSurface: old.frameSurface,
                frameSize: old.frameSize,
                liveLayer: old.liveLayer
            )
        }
        cardViews[id]?.updateTitle(title, url: url)
    }

    // MARK: - Safarium 120Hz GPU-Camera Page <-> Grid Zoom Geometry

    var fullPageRect: NSRect {
        NSRect(x: 0, y: 0, width: max(1, bounds.width), height: max(1, bounds.height))
    }

    /// Resting thumbnail rect (in `self` coordinates, below the 25pt card header) for `tabId`.
    func cardRect(for tabId: String?) -> NSRect {
        if let tabId, let card = cardViews[tabId] {
            let scrollOrig = scrollView.contentView.bounds.origin
            // The zooming card's frame is stretched during the zoom; its resting frame is the real target.
            let f = (card === zoomTargetCard && zoomCardRestFrame.width > 1) ? zoomCardRestFrame : card.frame
            let hh: CGFloat = TabOverviewCardView.headerHeight
            return NSRect(
                x: f.minX - scrollOrig.x,
                y: f.minY + hh - scrollOrig.y,
                width: max(1, f.width),
                height: max(1, f.height - hh)
            )
        }
        let p = fullPageRect
        let w = p.width * 0.35
        let h = w / 1.54
        return NSRect(x: p.midX - w * 0.5, y: p.midY - h * 0.5, width: w, height: h)
    }

    /// Returns the tab card ID under a window point (for cursor-targeted pinch-in zoom or middle-click close in Tab Overview).
    func tabId(atWindowPoint ptInWindow: NSPoint) -> String? {
        guard !isHidden else { return nil }
        let ptInSelf = convert(ptInWindow, from: nil)
        guard scrollView.frame.contains(ptInSelf) else { return nil }
        if !searchPillContainer.isHidden, (searchPillContainer.layer?.opacity ?? 1) > 0.05,
           searchPillContainer.frame.contains(ptInSelf) {
            return nil
        }
        let ptInCanvas = gridCanvasView.convert(ptInWindow, from: nil)
        for id in orderedVisibleIDs {
            if let card = cardViews[id], !card.isClosingGhost, card.frame.contains(ptInCanvas) {
                return id
            }
        }
        return nil
    }

    func beginZoomTransition(cards: [CardModel], tabId: String?, progress: CGFloat) {
        stopReflowAnimation(snapToTargets: false)
        stopInteractiveRendering(flush: false)
        springDisplayLink?.invalidate()
        springDisplayLink = nil
        springState = nil

        if let prev = zoomTargetCard {
            prev.setZoomPresentation(cardProgress: 1.0)
            prev.layer?.zPosition = 0
            restoreZoomCardFrame(prev)
        }

        self.cards = cards
        self.searchQuery = ""
        self.searchField.stringValue = ""
        self.keyboardSelectedIndex = -1
        self.zoomCardId = tabId ?? cards.first(where: { $0.isActive })?.id ?? cards.first?.id

        let tSetup0 = Self.debugFrames ? CACurrentMediaTime() : 0
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        gridCanvasView.layer?.transform = CATransform3DIdentity
        rebuildGrid()
        let tAfterRebuild = Self.debugFrames ? CACurrentMediaTime() : 0

        let targetCard = zoomCardId.flatMap { cardViews[$0] } ?? cardViews.values.first
        zoomTargetCard = targetCard
        for card in cardViews.values where card !== targetCard {
            card.layoutSubtreeIfNeeded()
        }
        let tAfterOtherLayout = Self.debugFrames ? CACurrentMediaTime() : 0
        if let card = targetCard {
            card.layer?.zPosition = 20
            let hh = TabOverviewCardView.headerHeight
            zoomCardRestFrame = card.frame
            zoomAnchorInDoc = NSRect(
                x: card.frame.minX,
                y: card.frame.minY + hh,
                width: max(1, card.frame.width),
                height: max(1, card.frame.height - hh)
            )
            prepareZoomCard(card)
        } else {
            let p = fullPageRect
            zoomAnchorInDoc = NSRect(x: p.midX - p.width * 0.175, y: p.midY - p.height * 0.175, width: p.width * 0.35, height: p.height * 0.35)
        }
        zoomScrollOrigin = scrollView.contentView.bounds.origin

        scrollView.contentView.wantsLayer = true
        scrollView.contentView.layer?.masksToBounds = false
        scrollView.layer?.masksToBounds = false
        gridCanvasView.layer?.masksToBounds = false

        setTransitionProgress(progress)
        toolbarBackdrop.isHidden = false
        self.isHidden = false
        let tBeforeCommit = Self.debugFrames ? CACurrentMediaTime() : 0
        CATransaction.commit()
        if Self.debugFrames {
            let tEnd = CACurrentMediaTime()
            fputs(String(format: "[overview-setup] enter cards=%d total=%.2fms rebuild=%.2fms otherLayout=%.2fms prep+prog=%.2fms commit=%.2fms\n",
                         cards.count,
                         (tEnd - tSetup0) * 1000,
                         (tAfterRebuild - tSetup0) * 1000,
                         (tAfterOtherLayout - tAfterRebuild) * 1000,
                         (tBeforeCommit - tAfterOtherLayout) * 1000,
                         (tEnd - tBeforeCommit) * 1000), stderr)
        }
    }

    /// Starts an exit zoom directly from the already-mounted card grid with ZERO view teardown or thumbnail reset.
    @discardableResult
    func beginExitZoomFromCurrentGrid(tabId: String?) -> Bool {
        guard !isHidden, !isTransitioning else { return false }
        let resolvedID = tabId ?? cards.first(where: { $0.isActive })?.id ?? cards.first?.id
        guard let resolvedID, let card = cardViews[resolvedID],
              card.frame.width > 1, card.frame.height > 1 else {
            return false
        }

        stopReflowAnimation(snapToTargets: false)
        stopInteractiveRendering(flush: false)
        springDisplayLink?.invalidate()
        springDisplayLink = nil
        springState = nil
        detachNonTargetLiveLayers(keepingTabID: resolvedID)
        onWillBeginExitZoom?(resolvedID)

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        gridCanvasView.layer?.transform = CATransform3DIdentity
        zoomCardId = resolvedID
        zoomTargetCard = card
        card.layer?.zPosition = 20

        let hh = TabOverviewCardView.headerHeight
        zoomCardRestFrame = card.frame
        zoomAnchorInDoc = NSRect(
            x: card.frame.minX,
            y: card.frame.minY + hh,
            width: max(1, card.frame.width),
            height: max(1, card.frame.height - hh)
        )
        prepareZoomCard(card)
        zoomScrollOrigin = scrollView.contentView.bounds.origin

        scrollView.contentView.wantsLayer = true
        scrollView.contentView.layer?.masksToBounds = false
        scrollView.layer?.masksToBounds = false
        gridCanvasView.layer?.masksToBounds = false

        setTransitionProgress(1.0)
        CATransaction.commit()
        return true
    }

    func interruptSpringForInteractivePinch() {
        springDisplayLink?.invalidate()
        springDisplayLink = nil
        springState = nil
    }

    /// Maps `zoomAnchorInDoc` directly onto `rect` (in `self` coordinates) via ONE GPU `CATransform3D` — zero CPU redraws at 120Hz!
    /// The scale is uniform (width-driven), like Safari: the zooming card keeps the page's real proportions and only its
    /// height changes (top-anchored), so it reveals the page below the fold instead of stretching the thumbnail.
    func setZoomFrame(_ rect: NSRect, backdrop: CGFloat) {
        zoomRect = rect
        backdropLevel = backdrop

        let page = fullPageRect
        let anchorW = max(1, zoomAnchorInDoc.width)
        let k = max(0.2, rect.width / anchorW)
        let fullK = page.width / anchorW
        let cardProgress: CGFloat = fullK > 1.01
            ? max(0, min(1, (fullK - k) / (fullK - 1)))
            : max(0, min(1, backdrop))
        transitionProgress = cardProgress

        CATransaction.begin()
        CATransaction.setDisableActions(true)

        // Real Safari: overview backdrop becomes solid quickly as soon as the page detaches from full-bleed edges
        // Fades go straight to layer opacity: NSView.alphaValue re-renders the views' contents (icons, text) every frame.
        // Solid within the first few % of travel: the full-size live page sits behind the backdrop, so a partly
        // transparent backdrop showed it as a ghost "double image" around a held, slightly shrunken pinch card,
        // while the 52pt toolbar strip dissolves smoothly across the final third of travel with zero 1-frame snap.
        setBackdropOpacity(cardProgress * 30, toolbarValue: cardProgress * 3.0)
        // Exact macOS 27.3 Safari (`01_ov_enter_6tabs.png` / `05_ov_exit_esc.png`):
        // Search Tabs stays hidden during the zoom-out and fades in cleanly as the grid lands; disappears immediately on exit.
        searchPillContainer.setLayerOpacity((cardProgress - 0.82) / 0.18)

        if let layer = gridCanvasView.layer {
            let b = gridCanvasView.bounds
            let ap = layer.anchorPoint
            let ax = zoomAnchorInDoc.minX
            let ay = zoomAnchorInDoc.minY
            let dxDoc = rect.minX + zoomScrollOrigin.x
            let dyDoc = rect.minY + zoomScrollOrigin.y
            let px = ap.x * b.width
            let py = ap.y * b.height
            let tx = dxDoc - px - k * (ax - px)
            let ty = dyDoc - py - k * (ay - py)

            var t = CATransform3DMakeTranslation(tx, ty, 0)
            t = CATransform3DScale(t, k, k, 1)
            layer.transform = t
        }
        if let card = zoomTargetCard {
            card.setZoomPresentation(cardProgress: cardProgress)
            // The card was laid out once at its tallest zoom height: per frame only its clip moves (no view geometry,
            // layout, tracking-area or redraw work), which kept pinch frames over the 120 Hz budget.
            card.setZoomVisibleBodyHeight(rect.height / k)
        }
        CATransaction.commit()
    }

    /// Lays the zooming card out once at the tallest height the zoom can show (the page's shape at the card's width)
    /// and clips it from there on.
    private func prepareZoomCard(_ card: TabOverviewCardView) {
        let page = fullPageRect
        let anchorW = max(1, zoomAnchorInDoc.width)
        let tallest = max(zoomAnchorInDoc.height, ceil(anchorW * page.height / max(1, page.width)) + 2)
        var f = zoomCardRestFrame
        f.size.height = TabOverviewCardView.headerHeight + tallest
        if card.frame != f {
            card.frame = f
            card.layoutSubtreeIfNeeded()
        }
        card.beginZoomClip()
    }

    // MARK: - Interactive (pinch) frames: drawn once per display refresh

    private var interactiveLink: CADisplayLink?
    private var pendingInteractiveFrame: (rect: NSRect, backdrop: CGFloat)?

    /// Pinch input records the newest frame; a 120 Hz display link draws it. Trackpad events arrive off-vsync and
    /// committing a Core Animation transaction per event both wasted work and judders against the display.
    func setInteractiveZoomFrame(_ rect: NSRect, backdrop: CGFloat) {
        zoomRect = rect
        backdropLevel = backdrop
        pendingInteractiveFrame = (rect, backdrop)
        guard interactiveLink == nil else { return }
        let link = displayLink(target: self, selector: #selector(handleInteractiveDisplayLink(_:)))
        link.preferFullRefreshRate()
        link.add(to: .main, forMode: .common)
        link.add(to: .main, forMode: .eventTracking)
        interactiveLink = link
    }

    @objc private func handleInteractiveDisplayLink(_ link: CADisplayLink) {
        guard let p = pendingInteractiveFrame else { return }
        pendingInteractiveFrame = nil
        let t0 = CACurrentMediaTime()
        setZoomFrame(p.rect, backdrop: p.backdrop)
        if Self.debugFrames { pinchStats.add(start: t0, end: CACurrentMediaTime()) }
    }

    private func stopInteractiveRendering(flush: Bool) {
        if Self.debugFrames { pinchStats.flush() }
        if flush, let p = pendingInteractiveFrame, zoomCardId != nil { setZoomFrame(p.rect, backdrop: p.backdrop) }
        pendingInteractiveFrame = nil
        interactiveLink?.invalidate()
        interactiveLink = nil
    }

    private func restoreZoomCardFrame(_ card: TabOverviewCardView) {
        card.endZoomClip()
        guard zoomCardRestFrame.width > 1, card.frame != zoomCardRestFrame else { return }
        card.frame = zoomCardRestFrame
        card.layoutSubtreeIfNeeded()
    }

    func setTransitionProgress(_ raw: CGFloat) {
        let p = max(0, min(1, raw))
        transitionProgress = p
        guard zoomCardId != nil else {
            setBackdropOpacity(p)
            return
        }
        let a = fullPageRect
        let b = cardRect(for: zoomCardId)
        setZoomFrame(
            NSRect(
                x: a.minX + (b.minX - a.minX) * p,
                y: a.minY + (b.minY - a.minY) * p,
                width: a.width + (b.width - a.width) * p,
                height: a.height + (b.height - a.height) * p
            ),
            backdrop: p
        )
    }

    /// Vsync-locked 120Hz `CADisplayLink` analytical damped spring with continuous velocity handoff.
    func springZoom(
        to target: NSRect,
        backdrop: CGFloat,
        duration: Double,
        bounce: Double,
        velocity: Double = 0,
        completion: @escaping () -> Void
    ) {
        stopInteractiveRendering(flush: true)
        springDisplayLink?.invalidate()
        springDisplayLink = nil

        let omega = 5.0 / max(0.05, duration)
        let zeta = max(0.05, 1.0 - bounce)

        springState = SpringZoomState(
            startRect: zoomRect,
            targetRect: target,
            startBackdrop: backdropLevel,
            targetBackdrop: backdrop,
            duration: duration,
            omega: omega,
            zeta: zeta,
            velocity: velocity,
            elapsed: 0,
            lastTickTime: 0,
            completion: completion
        )

        let link = displayLink(target: self, selector: #selector(handleSpringDisplayLink(_:)))
        link.preferFullRefreshRate()
        link.add(to: .main, forMode: .common)
        link.add(to: .main, forMode: .eventTracking)
        springDisplayLink = link
    }

    /// `SAFARIUM_DEBUG_OVERVIEW=1`: per-animation frame cadence and main-thread cost, printed to stderr.
    static let debugFrames = ProcessInfo.processInfo.environment["SAFARIUM_DEBUG_OVERVIEW"] == "1"
    private var debugFrameTimes: [CFTimeInterval] = []
    private var debugMaxWork: CFTimeInterval = 0
    private var pinchStats = FrameStats(label: "pinch")

    @objc private func handleSpringDisplayLink(_ link: CADisplayLink) {
        guard var st = springState else {
            link.invalidate()
            springDisplayLink = nil
            return
        }
        let workStart = CACurrentMediaTime()
        defer {
            if Self.debugFrames {
                debugFrameTimes.append(workStart)
                debugMaxWork = max(debugMaxWork, CACurrentMediaTime() - workStart)
                if springState == nil, debugFrameTimes.count > 1 {
                    let gaps = zip(debugFrameTimes.dropFirst(), debugFrameTimes).map { $0 - $1 }
                    let mean = gaps.reduce(0, +) / Double(gaps.count)
                    let slow = gaps.enumerated().filter { $0.element > 0.0125 }.map { String(format: "#%d:%.1f", $0.offset, $0.element * 1000) }
                    fputs(String(format: "[overview] frames=%d meanGap=%.2fms maxGap=%.2fms maxWork=%.2fms fps=%.0f slow=%@\n",
                                 debugFrameTimes.count, mean * 1000, (gaps.max() ?? 0) * 1000, debugMaxWork * 1000, 1 / mean,
                                 slow.joined(separator: ",")), stderr)
                    debugFrameTimes.removeAll()
                    debugMaxWork = 0
                }
            }
        }
        // Anchor real wall-clock elapsed time on the first displayLink tick so setup work never skips frame 0,
        // while keeping identical wall-clock speed across 60 Hz and 120 Hz displays and clamping any single hitch.
        let dt: Double
        if st.lastTickTime == 0 {
            let nominal = link.targetTimestamp > link.timestamp ? (link.targetTimestamp - link.timestamp) : (1.0 / 120.0)
            dt = max(0.004, min(1.0 / 60.0, nominal))
        } else {
            dt = max(0.001, min(1.0 / 30.0, workStart - st.lastTickTime))
        }
        st.elapsed += dt
        st.lastTickTime = workStart
        springState = st

        let dur = max(0.05, st.duration)
        let t = st.elapsed
        let f: CGFloat
        let done: Bool
        if abs(st.velocity) > 0.05 {
            // Preserve trackpad pinch release velocity with a crisp analytical spring that finishes without tail crawl.
            let x: Double
            if st.zeta < 0.999 {
                let wd = st.omega * sqrt(1.0 - st.zeta * st.zeta)
                x = exp(-st.zeta * st.omega * t) * (cos(wd * t) + ((st.zeta * st.omega - st.velocity) / wd) * sin(wd * t))
            } else {
                x = exp(-st.omega * t) * (1.0 + (st.omega - st.velocity) * t)
            }
            done = (t >= dur * 0.45 && abs(x) < 0.008) || t >= dur * 1.25
            f = done ? 1.0 : CGFloat(1.0 - x)
        } else {
            // Matches Safari 27.3 (`20_overview_enter` ~150 ms / `21_overview_exit` ~165 ms): pure log-scale
            // exponential ease-out normalized over [0, duration] so it arrives cleanly with zero 95%-99.8% crawl.
            let kExp = 3.8
            let u = min(1.0, t / dur)
            let raw = 1.0 - exp(-kExp * u)
            let norm = 1.0 - exp(-kExp)
            done = u >= 1.0
            f = done ? 1.0 : CGFloat(min(1.0, max(0.0, raw / norm)))
        }
        let ff: CGFloat = done ? 1.0 : f

        let anchorW = max(1.0, zoomAnchorInDoc.width)
        let kStart = max(0.2, st.startRect.width / anchorW)
        let kTarget = max(0.2, st.targetRect.width / anchorW)
        let rectProgress: CGFloat
        if !done && abs(kTarget - kStart) > 0.01 {
            let kCur = exp(log(kStart) + (log(kTarget) - log(kStart)) * ff)
            rectProgress = (kCur - kStart) / (kTarget - kStart)
        } else {
            rectProgress = ff
        }

        setZoomFrame(
            NSRect(
                x: st.startRect.minX + (st.targetRect.minX - st.startRect.minX) * rectProgress,
                y: st.startRect.minY + (st.targetRect.minY - st.startRect.minY) * rectProgress,
                width: st.startRect.width + (st.targetRect.width - st.startRect.width) * rectProgress,
                height: st.startRect.height + (st.targetRect.height - st.startRect.height) * rectProgress
            ),
            backdrop: st.startBackdrop + (st.targetBackdrop - st.startBackdrop) * max(0, min(1, ff))
        )

        if done {
            let completion = st.completion
            springState = nil
            link.invalidate()
            springDisplayLink = nil
            completion()
        }
    }

    func endZoomTransition(keepPresented: Bool) {
        stopInteractiveRendering(flush: false)
        springDisplayLink?.invalidate()
        springDisplayLink = nil
        springState = nil
        isPresented = keepPresented
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        gridCanvasView.layer?.transform = CATransform3DIdentity
        if let card = zoomTargetCard {
            card.layer?.zPosition = 0
            if keepPresented {
                card.setZoomPresentation(cardProgress: 1.0)
                restoreZoomCardFrame(card)
            } else {
                // Overview is about to hide and release all cards; skip redundant frame/layout churn on the final tick.
                card.endZoomClip()
            }
        }
        zoomTargetCard = nil
        zoomCardId = nil
        zoomAnchorInDoc = .zero
        zoomCardRestFrame = .zero
        scrollView.contentView.layer?.masksToBounds = true
        toolbarBackdrop.isHidden = !keepPresented
        setBackdropOpacity(1)
        searchPillContainer.setLayerOpacity(1)
        if !keepPresented {
            isHidden = true
            keyboardSelectedIndex = -1
        }
        CATransaction.commit()
        if !keepPresented {
            DispatchQueue.main.async { [weak self] in
                guard let self, self.isHidden, !self.isPresented, !self.isTransitioning else { return }
                self.onPresentationStateChanged?(false)
                self.releaseCachedCards()
            }
        } else {
            DispatchQueue.main.async { [weak self] in
                guard let self, self.isPresented, !self.isHidden, !self.isTransitioning else { return }
                self.onPresentationStateChanged?(true)
                if let win = self.window {
                    let frIsText = (win.firstResponder is NSTextView)
                    if !frIsText {
                        win.makeFirstResponder(self.searchField)
                    }
                }
            }
        }
    }

    // MARK: - Button / Keyboard Open & Close Convenience

    func openAnimated(cards: [CardModel], completion: (() -> Void)? = nil) {
        isPresented = true
        let activeId = cards.first(where: { $0.isActive })?.id ?? cards.first?.id
        if MotionPreference.reduced {
            beginZoomTransition(cards: cards, tabId: activeId, progress: 1.0)
            endZoomTransition(keepPresented: true)
            completion?()
            return
        }
        beginZoomTransition(cards: cards, tabId: activeId, progress: 0.0)
        onPresentationStateChanged?(true)
        springZoom(
            to: cardRect(for: activeId),
            backdrop: 1.0,
            duration: SafariMetrics.tabOverviewOpenDuration,
            bounce: SafariMetrics.tabOverviewOpenBounce
        ) { [weak self] in
            self?.endZoomTransition(keepPresented: true)
            completion?()
        }
    }

    func closeAnimated(selectingTabID targetID: String? = nil, beforeHide: (() -> Void)? = nil, completion: (() -> Void)? = nil) {
        guard !isHidden else {
            isPresented = false
            onPresentationStateChanged?(false)
            beforeHide?()
            completion?()
            return
        }
        if MotionPreference.reduced {
            isPresented = false
            beforeHide?()
            endZoomTransition(keepPresented: false)
            completion?()
            return
        }
        let chosen = targetID ?? cards.first(where: { $0.isActive })?.id ?? cards.first?.id
        if !isTransitioning {
            if !beginExitZoomFromCurrentGrid(tabId: chosen) {
                beginZoomTransition(cards: cards, tabId: chosen, progress: 1.0)
            }
        }
        isPresented = false
        springZoom(
            to: fullPageRect,
            backdrop: 0.0,
            duration: SafariMetrics.tabOverviewCloseDuration,
            bounce: SafariMetrics.tabOverviewCloseBounce
        ) { [weak self] in
            // Switch underlying live tab BEFORE hiding overview so the old tab never flashes for a frame!
            beforeHide?()
            self?.endZoomTransition(keepPresented: false)
            completion?()
        }
        if let chosen, let onBeginSelectTab {
            // Wake & prepare an inactive destination tab behind the opaque overview backdrop on the next turn
            // so Chromium paints it during the 180 ms exit zoom instead of stalling or flashing when overview hides.
            DispatchQueue.main.async { [weak self] in
                guard let self, !self.isHidden else { return }
                onBeginSelectTab(chosen)
            }
        }
    }

    func closeAnimatedIntoNewCard(
        _ model: CardModel,
        beforeHide: (() -> Void)? = nil,
        completion: (() -> Void)? = nil
    ) {
        guard !isHidden else {
            isPresented = false
            onPresentationStateChanged?(false)
            beforeHide?()
            completion?()
            return
        }

        stopReflowAnimation(snapToTargets: false)
        stopInteractiveRendering(flush: false)
        springDisplayLink?.invalidate()
        springDisplayLink = nil
        springState = nil

        if let prev = zoomTargetCard {
            prev.setZoomPresentation(cardProgress: 1.0)
            prev.layer?.zPosition = 0
            restoreZoomCardFrame(prev)
        }

        CATransaction.begin()
        CATransaction.setDisableActions(true)

        gridCanvasView.layer?.transform = CATransform3DIdentity
        if addCardView == nil {
            searchQuery = ""
            searchField.stringValue = ""
            layoutSubtreeIfNeeded()
            rebuildGrid()
            gridCanvasView.layoutSubtreeIfNeeded()
        }

        let targetFrame: NSRect
        if let addFrame = addCardView?.frame, addFrame.width > 10, addFrame.height > 10 {
            targetFrame = addFrame
        } else {
            let p = fullPageRect
            let w = p.width * 0.35
            let h = w / 1.54 + TabOverviewCardView.headerHeight
            targetFrame = NSRect(x: p.midX - w * 0.5, y: p.midY - h * 0.5, width: w, height: h)
        }

        addCardView?.isHidden = true

        let newCard = TabOverviewCardView(
            model: model,
            isDarkMode: isDarkMode,
            toolbarTopInsetPoints: toolbarTopInsetPoints,
            onSelect: {},
            onClose: {}
        )
        newCard.frame = targetFrame
        newCard.layer?.zPosition = 20
        gridCanvasView.addSubview(newCard)
        newCard.layoutSubtreeIfNeeded()

        cards.append(model)
        cardViews[model.id] = newCard
        zoomCardId = model.id
        zoomTargetCard = newCard

        let hh = TabOverviewCardView.headerHeight
        zoomCardRestFrame = targetFrame
        zoomAnchorInDoc = NSRect(
            x: targetFrame.minX,
            y: targetFrame.minY + hh,
            width: max(1, targetFrame.width),
            height: max(1, targetFrame.height - hh)
        )
        prepareZoomCard(newCard)
        zoomScrollOrigin = scrollView.contentView.bounds.origin

        scrollView.contentView.wantsLayer = true
        scrollView.contentView.layer?.masksToBounds = false
        scrollView.layer?.masksToBounds = false
        gridCanvasView.layer?.masksToBounds = false

        setTransitionProgress(1.0)
        CATransaction.commit()

        isPresented = false
        if MotionPreference.reduced {
            beforeHide?()
            endZoomTransition(keepPresented: false)
            completion?()
            return
        }
        springZoom(
            to: fullPageRect,
            backdrop: 0.0,
            duration: SafariMetrics.tabOverviewCloseDuration,
            bounce: SafariMetrics.tabOverviewCloseBounce
        ) { [weak self] in
            beforeHide?()
            self?.endZoomTransition(keepPresented: false)
            completion?()
        }
    }

    // MARK: - Grid Layout (`04_tab_overview.png` 1:1)

    override func layout() {
        super.layout()
        if !isHidden && !isTransitioning {
            if reflowDisplayLink != nil {
                stopReflowAnimation(snapToTargets: false)
            }
            layoutGridCards()
        }
    }

    private func makeCardView(for model: CardModel, allowClose: Bool) -> TabOverviewCardView {
        TabOverviewCardView(
            model: model,
            isDarkMode: isDarkMode,
            showCloseButton: allowClose,
            toolbarTopInsetPoints: toolbarTopInsetPoints,
            onSelect: { [weak self] in
                self?.closeAnimated(
                    selectingTabID: model.id,
                    beforeHide: {
                        self?.onSelectTab?(model.id)
                    }
                )
            },
            onClose: { [weak self] in
                self?.onCloseTab?(model.id)
            }
        )
    }

    private func rebuildGrid() {
        stopReflowAnimation(snapToTargets: false)
        for sub in gridCanvasView.subviews {
            sub.removeFromSuperview()
        }
        cardViews.removeAll()
        addCardView = nil

        let q = searchQuery.trimmingCharacters(in: .whitespacesAndNewlines)
        let visibleCards = q.isEmpty
            ? cards
            : cards.filter {
                $0.title.localizedCaseInsensitiveContains(q) ||
                ($0.url?.absoluteString.localizedCaseInsensitiveContains(q) ?? false)
            }

        let allowClose = cards.count > 1
        for model in visibleCards {
            let card = makeCardView(for: model, allowClose: allowClose)
            gridCanvasView.addSubview(card)
            cardViews[model.id] = card
        }

        if q.isEmpty {
            let addCard = TabOverviewAddCardView(isDarkMode: isDarkMode) { [weak self] in
                self?.onNewTab?()
            }
            gridCanvasView.addSubview(addCard)
            self.addCardView = addCard
        }

        layoutGridCards()
    }

    private func layoutGridCards() {
        let viewW = max(bounds.width, 640)

        let q = searchQuery.trimmingCharacters(in: .whitespacesAndNewlines)
        let orderedIDs: [String] = cards.compactMap { model in
            cardViews[model.id] != nil ? model.id : nil
        }
        self.orderedVisibleIDs = orderedIDs
        let totalItems = orderedIDs.count + (q.isEmpty ? 1 : 0)

        // Exact macOS 27.3 Safari grid (`ov_settled_2tabs_2x` & `ov_settled_6tabs_2x` @ 1200×800):
        // 4 columns for 4+ items at >=900pt width (50pt side margins, 20pt column gap, 45pt row gap, 63pt top margin -> 260×181pt cards).
        let cols: Int
        if totalItems <= 2 {
            cols = 2
        } else if totalItems == 3 || viewW < 900.0 {
            cols = 3
        } else {
            cols = 4
        }
        self.currentColumnCount = cols
        syncKeyboardSelectionRing()

        let horizontalMargin: CGFloat = (cols >= 4) ? 50.0 : ((cols == 3) ? 52.0 : 72.0)
        let interColGap: CGFloat = (cols >= 4) ? 20.0 : ((cols == 3) ? 24.0 : 40.0)
        let interRowGap: CGFloat = 45.0
        let topMargin: CGFloat = 63.0

        let usableW = max(320, viewW - horizontalMargin * 2 - interColGap * CGFloat(cols - 1))
        let maxCardW: CGFloat = (cols == 2) ? 460.0 : ((cols == 3) ? 360.0 : 320.0)
        let cardW = floor(min(usableW / CGFloat(cols), maxCardW))
        // Safari 27.3: the thumbnail has the window's live content aspect (260 x 156 at 1200 x 800 = the 1200 x 720
        // page area under the toolbar), so cards reshape with the window while the overview is open. 5:3 fallback.
        let page = fullPageRect
        let contentAspect = (page.width > 1 && page.height > 1) ? max(0.4, min(4.0, page.width / page.height)) : 5.0 / 3.0
        let cardH = round(cardW / contentAspect + TabOverviewCardView.headerHeight)

        let rowWidth = CGFloat(cols) * cardW + CGFloat(cols - 1) * interColGap
        let startX = floor((viewW - rowWidth) / 2.0)

        var maxY: CGFloat = topMargin
        for (idx, id) in orderedIDs.enumerated() {
            let col = idx % cols
            let row = idx / cols
            let x = startX + CGFloat(col) * (cardW + interColGap)
            let y = topMargin + CGFloat(row) * (cardH + interRowGap)
            let frame = NSRect(x: x, y: y, width: cardW, height: cardH)
            cardViews[id]?.frame = frame
            maxY = max(maxY, frame.maxY)
        }

        if let addCardView {
            let idx = orderedIDs.count
            let col = idx % cols
            let row = idx / cols
            let x = startX + CGFloat(col) * (cardW + interColGap)
            let y = topMargin + CGFloat(row) * (cardH + interRowGap)
            addCardView.frame = NSRect(x: x, y: y, width: cardW, height: cardH)
            maxY = max(maxY, y + cardH)
        }

        // The scroll view insets its content below the toolbar automatically: a canvas as tall as the view was always
        // scrollable by that inset, so an overlay scroll bar flashed on every open.
        let insets = scrollView.contentInsets
        let visibleH = max(1, bounds.height - insets.top - insets.bottom)
        gridCanvasView.frame = NSRect(x: 0, y: 0, width: viewW, height: max(visibleH, maxY + 60))
    }

    func controlTextDidChange(_ obj: Notification) {
        searchQuery = searchField.stringValue
        keyboardSelectedIndex = 0
        rebuildGrid()
    }

    func handleKeyDown(_ event: NSEvent) -> Bool {
        let mods = event.modifierFlags.intersection(.deviceIndependentFlagsMask)
        let activeTextView = window?.firstResponder as? NSTextView
        let isEditingSearch = (activeTextView?.delegate as? NSTextField === searchField)
        // If the user is typing in another text field (e.g. the toolbar address bar), never steal keys!
        if activeTextView != nil && !isEditingSearch {
            return false
        }

        switch event.keyCode {
        case 53: // Escape
            if !searchQuery.isEmpty {
                searchField.stringValue = ""
                searchQuery = ""
                keyboardSelectedIndex = -1
                rebuildGrid()
                return true
            }
            closeAnimated(completion: { [weak self] in self?.onDismiss?() })
            return true

        case 123, 124, 125, 126: // Left, Right, Down, Up
            guard !orderedVisibleIDs.isEmpty else { return false }
            let count = orderedVisibleIDs.count
            let cols = max(1, currentColumnCount)
            if keyboardSelectedIndex < 0 || keyboardSelectedIndex >= count {
                keyboardSelectedIndex = orderedVisibleIDs.firstIndex(where: { id in
                    cards.first(where: { $0.id == id })?.isActive == true
                }) ?? 0
            } else {
                switch event.keyCode {
                case 123: keyboardSelectedIndex = max(0, keyboardSelectedIndex - 1)
                case 124: keyboardSelectedIndex = min(count - 1, keyboardSelectedIndex + 1)
                case 126: keyboardSelectedIndex = max(0, keyboardSelectedIndex - cols)
                case 125: keyboardSelectedIndex = min(count - 1, keyboardSelectedIndex + cols)
                default: break
                }
            }
            syncKeyboardSelectionRing()
            return true

        case 36, 76: // Return / Enter
            guard !orderedVisibleIDs.isEmpty else { return false }
            let idx = (keyboardSelectedIndex >= 0 && keyboardSelectedIndex < orderedVisibleIDs.count) ? keyboardSelectedIndex : 0
            let targetID = orderedVisibleIDs[idx]
            closeAnimated(selectingTabID: targetID, beforeHide: { [weak self] in
                self?.onSelectTab?(targetID)
            })
            return true

        case 51, 117: // Backspace / Forward Delete (when not typing in Search Tabs)
            guard !isEditingSearch,
                  keyboardSelectedIndex >= 0,
                  keyboardSelectedIndex < orderedVisibleIDs.count else { return false }
            let targetID = orderedVisibleIDs[keyboardSelectedIndex]
            onCloseTab?(targetID)
            return true

        default:
            // Type-to-filter: any plain printable character focuses Search Tabs automatically
            if !isEditingSearch,
               !mods.contains(.command), !mods.contains(.control), !mods.contains(.option),
               let chars = event.characters, !chars.isEmpty,
               chars.unicodeScalars.allSatisfy({ $0.value >= 0x20 && $0.value != 0x7F }) {
                window?.makeFirstResponder(searchField)
                searchField.stringValue += chars
                searchQuery = searchField.stringValue
                keyboardSelectedIndex = 0
                rebuildGrid()
                if let editor = searchField.currentEditor() {
                    let len = (searchField.stringValue as NSString).length
                    editor.selectedRange = NSRange(location: len, length: 0)
                }
                return true
            }
            return false
        }
    }

    private func syncKeyboardSelectionRing() {
        let selectedID: String? = (keyboardSelectedIndex >= 0 && keyboardSelectedIndex < orderedVisibleIDs.count)
            ? orderedVisibleIDs[keyboardSelectedIndex]
            : nil
        for (id, view) in cardViews {
            view.setKeyboardSelected(id == selectedID)
        }
        if let selectedID, let view = cardViews[selectedID] {
            gridCanvasView.scrollToVisible(view.frame.insetBy(dx: -24, dy: -24))
        }
    }
}

private final class FlippedOverviewCanvas: NSView {
    override var isFlipped: Bool { true }
}

private final class TabOverviewCardView: NSView {
    static let headerHeight: CGFloat = 25.0
    private static let closeSymbol: NSImage? = AssetLoader.shared.symbol(named: "xmark", pointSize: 10.0, weight: .semibold)
    private static let titleFont: NSFont = NSFont.systemFont(ofSize: 12.0, weight: .semibold)

    private let onSelect: () -> Void
    private let onClose: () -> Void

    private let cardSurface = NSView()
    private let headerBar = NSView()
    private let titleLabel = NSTextField(labelWithString: "")
    private let closeButton = NSButton()
    private let snapshotView = EdgeToEdgeTopSnapshotView()
    var shownImageAspect: CGFloat? { snapshotView.shownImageAspect }
    private let fallbackPlaceholder = NSView()
    private var trackingArea: NSTrackingArea?
    private var isDarkMode: Bool
    private var canCloseCard: Bool
    private let isActiveCard: Bool
    private var isKeyboardSelected: Bool = false
    var isClosingGhost: Bool = false

    func setCanCloseCard(_ allow: Bool) {
        guard canCloseCard != allow else { return }
        canCloseCard = allow
        if !allow { middlePressed = false }
        closeButton.isHidden = !allow
        layoutHeaderSubviews(for: bounds.size)
    }

    func setKeyboardSelected(_ selected: Bool) {
        isKeyboardSelected = selected
        // Never draw a bright blue border around overview cards (matches native Safari Tab Overview).
        cardSurface.layer?.borderWidth = 0.0
        cardSurface.layer?.borderColor = nil
        layer?.shadowOpacity = selected ? 0.14 : 0.05
        layer?.shadowRadius = selected ? 8 : 4
    }

    func setToolbarTopInsetPoints(_ points: CGFloat) {
        snapshotView.toolbarTopInsetPoints = points
    }

    init(
        model: TabOverviewView.CardModel,
        isDarkMode: Bool,
        showCloseButton: Bool = true,
        toolbarTopInsetPoints: CGFloat = SafariMetrics.toolbarHeight,
        onSelect: @escaping () -> Void,
        onClose: @escaping () -> Void
    ) {
        self.onSelect = onSelect
        self.onClose = onClose
        self.isDarkMode = isDarkMode
        self.canCloseCard = showCloseButton
        self.isActiveCard = model.isActive
        let initSize = NSSize(width: 260, height: 181)
        super.init(frame: NSRect(origin: .zero, size: initSize))

        wantsLayer = true
        layer?.shadowColor = NSColor.black.cgColor
        layer?.shadowOpacity = 0.05
        layer?.shadowRadius = 4
        layer?.shadowOffset = CGSize(width: 0, height: -1)

        cardSurface.frame = NSRect(origin: .zero, size: initSize)
        cardSurface.autoresizingMask = [.width, .height]
        cardSurface.wantsLayer = true
        cardSurface.layer?.cornerRadius = 11.0
        cardSurface.layer?.cornerCurve = .continuous
        cardSurface.layer?.masksToBounds = true
        addSubview(cardSurface)

        headerBar.frame = NSRect(x: 0, y: initSize.height - Self.headerHeight, width: initSize.width, height: Self.headerHeight)
        headerBar.autoresizingMask = [.width, .minYMargin]
        headerBar.wantsLayer = true
        cardSurface.addSubview(headerBar)

        // Exact macOS 27.3 Safari (`ov_settled_6tabs_2x.png`): card header displays ONLY centered title text (no favicon).
        titleLabel.stringValue = model.title.isEmpty ? URLInputNormalizer.displayDomain(for: model.url) : model.title
        titleLabel.font = Self.titleFont
        titleLabel.alignment = .center
        titleLabel.lineBreakMode = .byTruncatingTail
        titleLabel.maximumNumberOfLines = 1
        headerBar.addSubview(titleLabel)

        closeButton.isBordered = false
        closeButton.image = Self.closeSymbol
        // Show `×` consistently on every closable card (both active and inactive) whenever >1 tab is open.
        closeButton.isHidden = !showCloseButton
        closeButton.target = self
        closeButton.action = #selector(closeTapped)
        headerBar.addSubview(closeButton)

        let bodyFrame = NSRect(x: 0, y: 0, width: initSize.width, height: initSize.height - Self.headerHeight)
        fallbackPlaceholder.frame = bodyFrame
        fallbackPlaceholder.autoresizingMask = [.width, .height]
        fallbackPlaceholder.wantsLayer = true
        cardSurface.addSubview(fallbackPlaceholder)

        snapshotView.frame = bodyFrame
        snapshotView.autoresizingMask = [.width, .height]
        // Every page (native and web) is drawn behind the toolbar now, so every snapshot carries the toolbar band.
        snapshotView.toolbarTopInsetPoints = toolbarTopInsetPoints
        snapshotView.trimsToolbarTopInset = true
        if let surface = model.frameSurface, model.frameSize.width > 1 {
            snapshotView.setFrameSurface(surface, size: model.frameSize)
        } else {
            snapshotView.snapshotImage = model.snapshot
        }
        snapshotView.setLiveLayer(model.liveLayer)
        cardSurface.addSubview(snapshotView)

        layoutHeaderSubviews(for: initSize)
        applyDarkMode(isDarkMode)
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    func setSnapshot(_ image: NSImage?) {
        snapshotView.snapshotImage = image
    }

    func setFrameSurface(_ surface: IOSurface, size: CGSize) {
        snapshotView.setFrameSurface(surface, size: size)
    }

    func updateLiveLayerSize(_ size: CGSize) {
        snapshotView.updateLiveLayerSize(size)
    }

    func setLiveLayer(_ layer: CALayer?) {
        snapshotView.setLiveLayer(layer)
    }

    var hasLiveLayer: Bool { snapshotView.hasLiveLayer }

    func updateTitle(_ title: String, url: URL?) {
        let display = title.isEmpty ? URLInputNormalizer.displayDomain(for: url) : title
        if titleLabel.stringValue != display {
            titleLabel.stringValue = display
        }
    }

    private var currentHeaderFraction: CGFloat = 1.0
    private var lastClipHeight: CGFloat = -1
    private var lastClipRadius: CGFloat = -1
    private var lastClipHeaderFraction: CGFloat = -1

    func setZoomPresentation(cardProgress p: CGFloat) {
        let clamped = max(0, min(1, p))
        let radius = 11.0 * clamped
        if abs((cardSurface.layer?.cornerRadius ?? -1) - radius) > 0.05 {
            cardSurface.layer?.cornerRadius = radius
        }
        // Match Safari 27.3 (`burst_exit_2t.png`): card header vanishes quickly as the card zooms up and only
        // fades in as the card settles into its grid slot, preventing a giant scaled header bar during zoom.
        let headerAlpha = max(0, min(1, (clamped - 0.58) / 0.42))
        currentHeaderFraction = headerAlpha
        headerBar.setLayerOpacity(headerAlpha)
        layer?.shadowOpacity = Float(0.05 * clamped)
        // When `zoomClipActive` is true, `setZoomVisibleBodyHeight` updates `shadowPath` immediately after.
        if !zoomClipActive, bounds.width > 1, bounds.height > 1 {
            let r = min(radius, min(bounds.width, bounds.height) * 0.5)
            layer?.shadowPath = CGPath(roundedRect: bounds, cornerWidth: r, cornerHeight: r, transform: nil)
        }
    }

    private var zoomClipActive: Bool = false

    /// Clips the zooming card using `cardSurface.layer`'s own `bounds` + `position` (`masksToBounds = true` +
    /// continuous `cornerRadius`) instead of a `CALayer.mask`, avoiding a full-Retina offscreen render pass on
    /// WindowServer every 120 Hz frame while scaling a live Chromium `CALayerHost`.
    func beginZoomClip() {
        guard !zoomClipActive else { return }
        zoomClipActive = true
        lastClipHeight = -1
        lastClipRadius = -1
        lastClipHeaderFraction = -1
    }

    /// Shows the visible header portion plus `bodyHeight` of the picture, top-anchored, without touching view geometry.
    /// Collapsing the clip top flush with `snapshotView` as `headerBar` fades out eliminates any transparent gray gap
    /// or floating top shadow above the zooming page.
    func setZoomVisibleBodyHeight(_ bodyHeight: CGFloat) {
        guard zoomClipActive, let surface = cardSurface.layer else { return }
        let maxBody = max(1, bounds.height - Self.headerHeight)
        let clampedBody = max(1, min(maxBody, bodyHeight))
        let radius = surface.cornerRadius
        if abs(clampedBody - lastClipHeight) < 0.25 &&
           abs(radius - lastClipRadius) < 0.1 &&
           abs(currentHeaderFraction - lastClipHeaderFraction) < 0.005 {
            return
        }
        lastClipHeight = clampedBody
        lastClipRadius = radius
        lastClipHeaderFraction = currentHeaderFraction
        let visibleHeader = Self.headerHeight * currentHeaderFraction
        let yBottom = bounds.height - Self.headerHeight - clampedBody
        let visH = max(1, clampedBody + visibleHeader)
        let r = CGRect(x: 0, y: yBottom, width: bounds.width, height: visH)
        let ap = surface.anchorPoint
        surface.bounds = r
        surface.position = CGPoint(x: r.origin.x + ap.x * r.width, y: r.origin.y + ap.y * r.height)
        let cr = min(radius, min(r.width, r.height) * 0.5)
        layer?.shadowPath = CGPath(roundedRect: r, cornerWidth: cr, cornerHeight: cr, transform: nil)
        snapshotView.zoomVisibleHeight = clampedBody
    }

    func endZoomClip() {
        guard zoomClipActive else { return }
        zoomClipActive = false
        if let surface = cardSurface.layer {
            let ap = surface.anchorPoint
            surface.bounds = bounds
            surface.position = CGPoint(x: ap.x * bounds.width, y: ap.y * bounds.height)
        }
        currentHeaderFraction = 1.0
        lastClipHeight = -1
        lastClipRadius = -1
        lastClipHeaderFraction = -1
        snapshotView.zoomVisibleHeight = nil
    }

    private func layoutHeaderSubviews(for size: NSSize) {
        let h = Self.headerHeight
        let sidePad: CGFloat = canCloseCard ? 26.0 : 10.0
        closeButton.frame = NSRect(x: 6.0, y: floor((h - 16.0) * 0.5), width: 16.0, height: 16.0)
        let titleH: CGFloat = 16.0
        let titleW = max(16.0, size.width - sidePad * 2.0)
        titleLabel.frame = NSRect(x: sidePad, y: floor((h - titleH) * 0.5), width: titleW, height: titleH)
    }

    override func layout() {
        super.layout()
        layoutHeaderSubviews(for: bounds.size)
        if !zoomClipActive, bounds.width > 1, bounds.height > 1 {
            if let surface = cardSurface.layer {
                let ap = surface.anchorPoint
                surface.bounds = bounds
                surface.position = CGPoint(x: ap.x * bounds.width, y: ap.y * bounds.height)
            }
            let r = min(cardSurface.layer?.cornerRadius ?? 12.0, min(bounds.width, bounds.height) * 0.5)
            layer?.shadowPath = CGPath(roundedRect: bounds, cornerWidth: r, cornerHeight: r, transform: nil)
        }
    }

    func applyDarkMode(_ dark: Bool) {
        self.isDarkMode = dark
        headerBar.layer?.backgroundColor = dark
            ? NSColor(srgbRed: 0.173, green: 0.173, blue: 0.180, alpha: 1.0).cgColor
            : NSColor.white.cgColor
        fallbackPlaceholder.layer?.backgroundColor = dark
            ? NSColor(srgbRed: 0.14, green: 0.14, blue: 0.15, alpha: 1.0).cgColor
            : NSColor(srgbRed: 0.96, green: 0.96, blue: 0.97, alpha: 1.0).cgColor
        titleLabel.textColor = dark ? NSColor.white.withAlphaComponent(0.92) : NSColor(srgbRed: 0.15, green: 0.15, blue: 0.17, alpha: 1.0)
        closeButton.contentTintColor = dark ? NSColor.white.withAlphaComponent(0.76) : NSColor.black.withAlphaComponent(0.62)
    }

    override func hitTest(_ point: NSPoint) -> NSView? {
        guard !isHidden, !isClosingGhost else { return nil }
        let local = convert(point, from: superview)
        guard bounds.contains(local) else { return nil }
        let ptInHeader = headerBar.convert(local, from: self)
        if !closeButton.isHidden && closeButton.frame.insetBy(dx: -4, dy: -4).contains(ptInHeader) {
            return closeButton
        }
        return self
    }

    override func mouseDown(with event: NSEvent) {
        let pt = headerBar.convert(event.locationInWindow, from: nil)
        if !closeButton.isHidden && closeButton.frame.insetBy(dx: -4, dy: -4).contains(pt) {
            super.mouseDown(with: event)
            return
        }
    }

    override func mouseUp(with event: NSEvent) {
        let local = convert(event.locationInWindow, from: nil)
        guard bounds.contains(local) else { return }
        let pt = headerBar.convert(event.locationInWindow, from: nil)
        if !closeButton.isHidden && closeButton.frame.insetBy(dx: -4, dy: -4).contains(pt) {
            return
        }
        onSelect()
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let trackingArea { removeTrackingArea(trackingArea) }
        let area = NSTrackingArea(rect: bounds, options: [.mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect], owner: self, userInfo: nil)
        addTrackingArea(area)
        trackingArea = area
    }

    private var middlePressed = false

    override func otherMouseDown(with event: NSEvent) {
        guard event.buttonNumber == 2, canCloseCard else {
            super.otherMouseDown(with: event)
            return
        }
        middlePressed = true
    }

    override func otherMouseUp(with event: NSEvent) {
        guard event.buttonNumber == 2 else {
            super.otherMouseUp(with: event)
            return
        }
        let wasPressed = middlePressed
        middlePressed = false
        let local = convert(event.locationInWindow, from: nil)
        if wasPressed && canCloseCard && bounds.contains(local) {
            onClose()
        }
    }

    override func mouseEntered(with event: NSEvent) {
        if canCloseCard { closeButton.isHidden = false }
        closeButton.contentTintColor = isDarkMode ? .white : .black
    }

    override func mouseExited(with event: NSEvent) {
        closeButton.contentTintColor = isDarkMode ? NSColor.white.withAlphaComponent(0.76) : NSColor.black.withAlphaComponent(0.62)
    }

    @objc private func cardTapped() { onSelect() }
    @objc private func closeTapped() { onClose() }
}

/// Pure GPU `CALayer` Retina tab snapshot (zero CPU redraws at 120Hz) with exact 52pt behind-toolbar top trim
/// so `y = 52..H` of full-bleed `webContentHost`/`startPageView` aligns pixel-for-pixel onto `TabOverviewView`.
private final class EdgeToEdgeTopSnapshotView: NSView {
    private let imageLayer = CALayer()
    private var imagePointSize: CGSize = .zero
    /// Width / visible height (below toolbar trim) of the shown page image; nil when unknown.
    var shownImageAspect: CGFloat? {
        let trim = max(0.0, toolbarTopInsetPoints)
        if let live = liveLayer, !live.isHidden, live.bounds.width > 1, live.bounds.height > 1 {
            let visH = (trimsToolbarTopInset && trim > 0.5 && live.bounds.height > trim + 100.0)
                ? (live.bounds.height - trim) : live.bounds.height
            return live.bounds.width / max(1.0, visH)
        }
        guard imagePointSize.width > 1, imagePointSize.height > 1 else { return nil }
        let visH = (trimsToolbarTopInset && trim > 0.5 && imagePointSize.height > trim + 100.0)
            ? (imagePointSize.height - trim) : imagePointSize.height
        return imagePointSize.width / max(1.0, visH)
    }

    var trimsToolbarTopInset: Bool = false {
        didSet { layoutImageLayer() }
    }

    var toolbarTopInsetPoints: CGFloat = SafariMetrics.toolbarHeight {
        didSet {
            guard abs(toolbarTopInsetPoints - oldValue) > 0.1 else { return }
            layoutImageLayer()
        }
    }

    var snapshotImage: NSImage? {
        didSet { updateImageContents() }
    }

    /// During a zoom the view keeps its tallest frame and is clipped; the picture is scaled for the visible height.
    var zoomVisibleHeight: CGFloat? {
        didSet { if zoomVisibleHeight != oldValue { layoutImageLayer() } }
    }

    private var liveLayer: CALayer?
    var hasLiveLayer: Bool { liveLayer != nil }
    private var lastAppliedImageFrame: CGRect = .null
    private var lastAppliedLiveScale: CGFloat = -1
    private var lastAppliedLivePos: CGPoint = .zero
    private var lastAppliedLiveHidden: Bool?
    private var lastAppliedImageHidden: Bool?

    private static func remoteContextID(of container: CALayer?) -> UInt32 {
        guard let sub = container?.sublayers?.first else { return 0 }
        return (sub.value(forKey: "contextId") as? NSNumber)?.uint32Value ?? 0
    }

    /// Live web content (a mirror of Chromium's GPU layer) drawn over the snapshot, scaled with one transform.
    func setLiveLayer(_ layer: CALayer?) {
        // Avoid tearing down and re-hosting the exact same remote CAContext when syncing mirrors.
        if let existing = liveLayer, let incoming = layer {
            let oldCtx = Self.remoteContextID(of: existing)
            let newCtx = Self.remoteContextID(of: incoming)
            if oldCtx != 0 && oldCtx == newCtx {
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                if incoming.bounds.width > 1, incoming.bounds.height > 1 {
                    existing.bounds = incoming.bounds
                }
                layoutImageLayer()
                CATransaction.commit()
                return
            }
        }
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        liveLayer?.removeFromSuperlayer()
        liveLayer = layer
        lastAppliedLiveScale = -1
        lastAppliedLiveHidden = nil
        lastAppliedImageHidden = nil
        if let layer {
            layer.anchorPoint = .zero
            self.layer?.addSublayer(layer)
            if imagePointSize.width < 1 { imagePointSize = layer.bounds.size }
            layoutImageLayer()
        } else {
            imageLayer.isHidden = false
        }
        CATransaction.commit()
    }

    /// Updates the live mirror's logical bounds on window resize so active cards reflow at 120 Hz.
    func updateLiveLayerSize(_ size: CGSize) {
        guard let live = liveLayer, size.width > 1, size.height > 1 else { return }
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        live.bounds = CGRect(origin: .zero, size: size)
        layoutImageLayer()
        CATransaction.commit()
    }

    /// Shows a pixel-exact IOSurface frame copy directly (shared with the window server, no decode or copy).
    func setFrameSurface(_ surface: IOSurface, size: CGSize) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        imagePointSize = size
        lastAppliedImageFrame = .null
        lastAppliedImageHidden = nil
        imageLayer.contents = surface
        layoutImageLayer()
        CATransaction.commit()
    }

    override var isFlipped: Bool { false }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.masksToBounds = true
        imageLayer.contentsGravity = .resize
        imageLayer.minificationFilter = .linear
        imageLayer.magnificationFilter = .linear
        layer?.addSublayer(imageLayer)
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    override func layout() {
        super.layout()
        layoutImageLayer()
    }

    private func updateImageContents() {
        guard let image = snapshotImage,
              let cgImage = image.cgImage(forProposedRect: nil, context: nil, hints: nil) else {
            imageLayer.contents = nil
            imagePointSize = .zero
            return
        }
        let ptW = image.size.width > 1 ? image.size.width : CGFloat(cgImage.width) * 0.5
        let ptH = image.size.height > 1 ? image.size.height : CGFloat(cgImage.height) * 0.5
        imagePointSize = CGSize(width: ptW, height: ptH)
        lastAppliedImageFrame = .null
        lastAppliedImageHidden = nil

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        imageLayer.contents = cgImage
        layoutImageLayer()
        CATransaction.commit()
    }

    private func layoutImageLayer() {
        guard imagePointSize.width > 1, imagePointSize.height > 1,
              bounds.width > 1, bounds.height > 1 else {
            return
        }
        // Snapshots are full-bleed (the page runs behind the toolbar); the overview's page rect starts below the
        // toolbar, so the toolbar band is trimmed to line the card up exactly with the live page.
        let trimPoints = max(0.0, toolbarTopInsetPoints)
        let topTrimFraction: CGFloat = (trimsToolbarTopInset && trimPoints > 0.5 && imagePointSize.height > trimPoints + 100.0)
            ? min(0.30, trimPoints / imagePointSize.height)
            : 0.0
        let visibleH = imagePointSize.height * (1.0 - topTrimFraction)
        let fitH = min(bounds.height, zoomVisibleHeight ?? bounds.height)
        let scale = max(bounds.width / imagePointSize.width, fitH / max(1.0, visibleH))
        let drawW = imagePointSize.width * scale
        let drawH = imagePointSize.height * scale
        let trimPts = drawH * topTrimFraction
        let drawX = (bounds.width - drawW) * 0.5
        // Non-flipped coords: top of `snapshotView` is `bounds.height`, so shifting up by `trimPts` clips the top 52pt cleanly
        let drawY = (bounds.height + trimPts) - drawH

        let newImgFrame = CGRect(x: drawX, y: drawY, width: drawW, height: drawH)
        let imgFrameChanged = lastAppliedImageFrame.isNull ||
            abs(newImgFrame.origin.x - lastAppliedImageFrame.origin.x) > 0.25 ||
            abs(newImgFrame.origin.y - lastAppliedImageFrame.origin.y) > 0.25 ||
            abs(newImgFrame.width - lastAppliedImageFrame.width) > 0.25 ||
            abs(newImgFrame.height - lastAppliedImageFrame.height) > 0.25

        if let live = liveLayer, live.bounds.width > 1, live.bounds.height > 1 {
            // Compute uniform aspect-fill scale strictly from the live layer's own bounds so a stale
            // snapshot aspect ratio can never non-uniformly stretch the live Chromium surface.
            let liveW = live.bounds.width
            let liveH = live.bounds.height
            let liveTrimFrac: CGFloat = (trimsToolbarTopInset && trimPoints > 0.5 && liveH > trimPoints + 100.0)
                ? min(0.30, trimPoints / liveH)
                : 0.0
            let liveVisibleH = liveH * (1.0 - liveTrimFrac)
            let liveScale = max(bounds.width / liveW, fitH / max(1.0, liveVisibleH))
            let liveDrawW = liveW * liveScale
            let liveDrawH = liveH * liveScale
            let liveTrimPts = liveDrawH * liveTrimFrac
            let liveDrawX = (bounds.width - liveDrawW) * 0.5
            let liveDrawY = (bounds.height + liveTrimPts) - liveDrawH
            let cardAspect = bounds.width / max(1.0, fitH)
            let liveAspect = liveW / max(1.0, liveVisibleH)
            let imageAspect = imagePointSize.width / max(1.0, visibleH)
            let imageMatches = imagePointSize.width > 1 && imagePointSize.height > 1 && abs(imageAspect / cardAspect - 1.0) < 0.06
            // Keep the live GPU mirror visible whenever it's zooming, matches the card aspect within tolerance,
            // or there is no aspect-matching snapshot to fall back to (avoids surfacing stale standby frames).
            let liveFits = zoomVisibleHeight != nil || !imageMatches || abs(liveAspect / cardAspect - 1.0) < 0.12
            let wantLiveHidden = !liveFits
            let wantImageHidden = liveFits
            let livePos = CGPoint(x: liveDrawX, y: liveDrawY)
            let liveChanged = abs(liveScale - lastAppliedLiveScale) > 0.0005 ||
                abs(livePos.x - lastAppliedLivePos.x) > 0.25 ||
                abs(livePos.y - lastAppliedLivePos.y) > 0.25 ||
                lastAppliedLiveHidden != wantLiveHidden ||
                lastAppliedImageHidden != wantImageHidden
            guard imgFrameChanged || liveChanged else { return }

            CATransaction.begin()
            CATransaction.setDisableActions(true)
            if imgFrameChanged {
                imageLayer.frame = newImgFrame
                lastAppliedImageFrame = newImgFrame
            }
            if liveChanged {
                live.transform = CATransform3DMakeScale(liveScale, liveScale, 1)
                live.position = livePos
                live.isHidden = wantLiveHidden
                imageLayer.isHidden = wantImageHidden
                lastAppliedLiveScale = liveScale
                lastAppliedLivePos = livePos
                lastAppliedLiveHidden = wantLiveHidden
                lastAppliedImageHidden = wantImageHidden
            }
            CATransaction.commit()
        } else {
            let needShowImage = lastAppliedImageHidden != false
            guard imgFrameChanged || needShowImage else { return }
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            if imgFrameChanged {
                imageLayer.frame = newImgFrame
                lastAppliedImageFrame = newImgFrame
            }
            if needShowImage {
                imageLayer.isHidden = false
                lastAppliedImageHidden = false
            }
            CATransaction.commit()
        }
    }
}

private final class TabOverviewAddCardView: NSView {
    private let onClick: () -> Void
    private let plusImageView = NSImageView()
    private var isDarkMode: Bool

    init(isDarkMode: Bool, onClick: @escaping () -> Void) {
        self.onClick = onClick
        self.isDarkMode = isDarkMode
        super.init(frame: .zero)

        wantsLayer = true
        layer?.cornerRadius = 11.0
        layer?.cornerCurve = .continuous

        plusImageView.translatesAutoresizingMaskIntoConstraints = false
        plusImageView.image = AssetLoader.shared.symbol(named: "plus", pointSize: 34.0, weight: .light)
        plusImageView.imageScaling = .scaleProportionallyDown
        addSubview(plusImageView)

        NSLayoutConstraint.activate([
            plusImageView.centerXAnchor.constraint(equalTo: centerXAnchor),
            plusImageView.centerYAnchor.constraint(equalTo: centerYAnchor),
            plusImageView.widthAnchor.constraint(equalToConstant: 44),
            plusImageView.heightAnchor.constraint(equalToConstant: 44)
        ])

        applyDarkMode(isDarkMode)

        let click = NSClickGestureRecognizer(target: self, action: #selector(tapped))
        addGestureRecognizer(click)
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    func applyDarkMode(_ dark: Bool) {
        self.isDarkMode = dark
        // Exact macOS 27.3 Safari `+` card (`ov_settled_6tabs_2x`: RGB 206,206,206 = 0.808 light, #2C2C2E dark).
        layer?.backgroundColor = dark
            ? NSColor(srgbRed: 0.173, green: 0.173, blue: 0.180, alpha: 1.0).cgColor
            : NSColor(srgbRed: 0.808, green: 0.808, blue: 0.808, alpha: 1.0).cgColor
        plusImageView.contentTintColor = dark
            ? NSColor(srgbRed: 0.596, green: 0.596, blue: 0.616, alpha: 1.0)
            : NSColor(srgbRed: 0.365, green: 0.365, blue: 0.380, alpha: 1.0)
    }

    @objc private func tapped() { onClick() }
}

extension CADisplayLink {
    /// AppKit display links may settle at 60 Hz on ProMotion screens unless asked: UI animations want every refresh.
    func preferFullRefreshRate() {
        preferredFrameRateRange = CAFrameRateRange(minimum: 80, maximum: 120, preferred: 120)
    }
}

extension CAAnimation {
    /// Opts Core Animation layer animations into full 120 Hz ProMotion cadence instead of defaulting to 60 Hz.
    func preferFullRefreshRate() {
        preferredFrameRateRange = CAFrameRateRange(minimum: 80, maximum: 120, preferred: 120)
    }
}

/// Debug frame-cadence recorder (`SAFARIUM_DEBUG_OVERVIEW=1`).
struct FrameStats {
    let label: String
    private var starts: [CFTimeInterval] = []
    private var maxWork: CFTimeInterval = 0
    private var slowWork: [String] = []
    init(label: String) { self.label = label }
    mutating func add(start: CFTimeInterval, end: CFTimeInterval) {
        if end - start > 0.004 { slowWork.append(String(format: "#%d:%.1f", starts.count, (end - start) * 1000)) }
        starts.append(start)
        maxWork = max(maxWork, end - start)
    }
    mutating func flush() {
        defer { starts.removeAll(); maxWork = 0; slowWork.removeAll() }
        guard starts.count > 1 else { return }
        let gaps = zip(starts.dropFirst(), starts).map { $0 - $1 }
        let mean = gaps.reduce(0, +) / Double(gaps.count)
        let slowGaps = gaps.enumerated().filter { $0.element > 0.0125 }.map { String(format: "#%d:%.1f", $0.offset, $0.element * 1000) }
        fputs(String(format: "[overview-%@] frames=%d fps=%.0f maxGap=%.1fms maxWork=%.1fms slowGaps=%@ slowWork=%@\n",
                     label, starts.count, 1 / mean, (gaps.max() ?? 0) * 1000, maxWork * 1000,
                     slowGaps.joined(separator: ","), slowWork.joined(separator: ",")), stderr)
    }
}

extension NSView {
    /// Per-frame fades: sets the backing layer's opacity only (alphaValue also re-renders the view's contents).
    func setLayerOpacity(_ value: CGFloat) {
        let v = Float(max(0, min(1, value)))
        if alphaValue != 1 { alphaValue = 1 }
        if let layer, layer.opacity != v { layer.opacity = v }
    }
}
