import AppKit
import QuartzCore

/// Toolbar placement zones where extension icons can be freely dragged and dropped —
/// either as standalone Liquid Glass capsules or merged directly into native toolbar button groups.
enum ExtensionToolbarZone: String, CaseIterable, Codable {
    case inSidebarGroup
    case afterSidebar
    case inBackForwardGroup
    case leftOfAddressBar
    case rightOfAddressBar
    case inRightActionsGroup
    case trailing

    var isMergedGroup: Bool {
        switch self {
        case .inSidebarGroup, .inBackForwardGroup, .inRightActionsGroup:
            return true
        case .afterSidebar, .leftOfAddressBar, .rightOfAddressBar, .trailing:
            return false
        }
    }

    static let standaloneZones: [ExtensionToolbarZone] = [
        .afterSidebar, .leftOfAddressBar, .rightOfAddressBar, .trailing
    ]

    static let mergedGroupZones: [ExtensionToolbarZone] = [
        .inSidebarGroup, .inBackForwardGroup, .inRightActionsGroup
    ]
}

/// Live toolbar references captured for cross-toolbar zone hit-testing and floating drag overlay.
struct ToolbarExtensionLandmarks {
    let toolbarView: NSView
    let overlayHostView: NSView
    let sidebarView: NSView
    let backForwardView: NSView
    let addressBarView: NSView
    let rightActionsView: NSView
}

/// Coordinates free drag-and-drop reordering of extension icons across all toolbar zones AND directly
/// inside native Liquid Glass button groups (`sidebarCapsule`, `backForwardCapsule`, `rightActionCapsule`).
final class ExtensionsToolbarCoordinator {
    var onClickExtension: ((BrowserExtensionItem, NSView) -> Void)?
    var onManageExtension: ((BrowserExtensionItem, NSView) -> Void)?
    var onEditExtension: ((BrowserExtensionItem) -> Void)?
    var onRemoveExtension: ((String) -> Void)?
    var onOpenChromeWebStore: (() -> Void)?
    var onCustomizeToolbar: (() -> Void)?
    var contextMenuProvider: ((String) -> [BrowserExtensionContextMenuItem])?
    var onTriggerContextMenuItem: ((String, String) -> Void)?
    var onDragWillBegin: (() -> Void)?
    var onLayoutNeedsUpdate: ((Bool) -> Void)?
    var onToolbarItemsDidChange: (() -> Void)?
    var landmarkProvider: (() -> ToolbarExtensionLandmarks)?

    static let layoutDidChangeNotification = Notification.Name("SafariumExtensionToolbarLayoutDidChange")
    static let regularLayoutDefaultsKey = "Safarium.ExtensionToolbarLayout.v3"
    static let privateLayoutDefaultsKey = "Safarium.Private.ExtensionToolbarLayout.v3"
    private static let v2LayoutDefaultsKey = "Safarium.ExtensionToolbarLayout.v2"
    private static let legacyOrderDefaultsKey = "Safarium.ExtensionToolbarOrder"

    let isPrivate: Bool
    private var layoutDefaultsKey: String {
        isPrivate ? Self.privateLayoutDefaultsKey : Self.regularLayoutDefaultsKey
    }
    private var layoutSyncObserver: NSObjectProtocol?

    struct PersistedToolbarLayout: Codable {
        var standalone: [String: [String]]
        var mergedTokens: [String: [String]]
        var hidden: [String]?
    }

    private let capsules: [ExtensionToolbarZone: ExtensionsToolbarCapsuleView]
    private var mergedGroups: [ExtensionToolbarZone: GlassActionCapsule] = [:]
    private var allExtensionsByID: [String: BrowserExtensionItem] = [:]
    private var hiddenFromToolbarIDs = Set<String>()
    private var currentTheme: AdaptiveChromeTheme = .defaultLight

    private struct DragSession {
        let item: BrowserExtensionItem
        let originZone: ExtensionToolbarZone
        let originIndex: Int
        var currentZone: ExtensionToolbarZone
        var currentIndex: Int
        let startWindowPoint: NSPoint
        let cursorOffset: NSPoint
        var hasStartedDragging: Bool
        var isOutsideToolbar: Bool
        var isRemovalArmed: Bool
        var armRemovalWork: DispatchWorkItem?
        weak var candidateButton: ExtensionToolbarIconButton?
        var detachedButton: ExtensionToolbarIconButton?
        var floatingView: FloatingDraggedExtensionView?
        var landmarks: ToolbarExtensionLandmarks?
    }
    private var dragSession: DragSession?
    private var pendingDropCleanup: (() -> Void)?

    var isDragSessionActive: Bool { dragSession != nil }

    init(isPrivate: Bool = false) {
        self.isPrivate = isPrivate
        var map: [ExtensionToolbarZone: ExtensionsToolbarCapsuleView] = [:]
        for zone in ExtensionToolbarZone.standaloneZones {
            map[zone] = ExtensionsToolbarCapsuleView(zone: zone)
        }
        self.capsules = map

        for zone in ExtensionToolbarZone.standaloneZones {
            guard let cap = map[zone] else { continue }
            cap.onClickExtension = { [weak self] item, anchor in
                self?.onClickExtension?(item, anchor)
            }
            cap.onEditExtension = { [weak self] item in self?.onEditExtension?(item) }
            cap.onManageExtension = { [weak self] item, anchor in
                self?.onManageExtension?(item, anchor)
            }
            cap.onRemoveExtension = { [weak self] id in
                self?.onRemoveExtension?(id)
            }
            cap.onOpenChromeWebStore = { [weak self] in
                self?.onOpenChromeWebStore?()
            }
            cap.onCustomizeToolbar = { [weak self] in
                self?.onCustomizeToolbar?()
            }
            cap.contextMenuProvider = { [weak self] extID in
                self?.contextMenuProvider?(extID) ?? []
            }
            cap.onTriggerContextMenuItem = { [weak self] extID, itemID in
                self?.onTriggerContextMenuItem?(extID, itemID)
            }
        }

        layoutSyncObserver = NotificationCenter.default.addObserver(
            forName: Self.layoutDidChangeNotification,
            object: nil,
            queue: .main
        ) { [weak self] note in
            guard let self else { return }
            if let sender = note.object as AnyObject?, sender === self { return }
            guard (note.userInfo?["isPrivate"] as? Bool) == self.isPrivate else { return }
            let items = Array(self.allExtensionsByID.values)
            self.update(extensions: items, animated: true)
            self.onLayoutNeedsUpdate?(true)
            self.onToolbarItemsDidChange?()
        }
    }

    deinit {
        if let layoutSyncObserver {
            NotificationCenter.default.removeObserver(layoutSyncObserver)
        }
    }

    func registerMergedGroup(_ group: GlassActionCapsule, for zone: ExtensionToolbarZone) {
        guard zone.isMergedGroup else { return }
        mergedGroups[zone] = group
    }

    func capsule(for zone: ExtensionToolbarZone) -> ExtensionsToolbarCapsuleView {
        // Merged-group zones have no standalone capsule; fall back instead of crashing.
        capsules[zone] ?? capsules[.leftOfAddressBar]!
    }

    var allCapsules: [ExtensionsToolbarCapsuleView] {
        ExtensionToolbarZone.standaloneZones.compactMap { capsules[$0] }
    }

    func requiredWidth(for zone: ExtensionToolbarZone) -> CGFloat {
        capsules[zone]?.requiredWidth ?? 0.0
    }

    func anchorButton(forExtensionID id: String) -> NSView? {
        for zone in ExtensionToolbarZone.standaloneZones {
            if let btn = capsules[zone]?.anchorButton(forExtensionID: id) {
                return btn
            }
        }
        for zone in ExtensionToolbarZone.mergedGroupZones {
            if let btn = mergedGroups[zone]?.anchorExtensionButton(forExtensionID: id) {
                return btn
            }
        }
        return nil
    }

    func firstVisibleCapsule() -> NSView? {
        for zone in [ExtensionToolbarZone.leftOfAddressBar, .rightOfAddressBar, .afterSidebar, .trailing] {
            if let cap = capsules[zone], !cap.isHidden, cap.requiredWidth > 0 {
                return cap
            }
        }
        for zone in [ExtensionToolbarZone.inRightActionsGroup, .inBackForwardGroup, .inSidebarGroup] {
            if let grp = mergedGroups[zone], !grp.isHidden, grp.hasMergedExtensions {
                return grp
            }
        }
        return nil
    }

    func containsWindowPoint(_ ptInWindow: NSPoint) -> Bool {
        for cap in allCapsules where !cap.isHidden {
            let local = cap.convert(ptInWindow, from: nil)
            if cap.bounds.contains(local) {
                return true
            }
        }
        for grp in mergedGroups.values where !grp.isHidden {
            if grp.containsMergedExtension(atWindowPoint: ptInWindow) {
                return true
            }
        }
        return false
    }

    private func makeWiredExtensionButton(for item: BrowserExtensionItem) -> ExtensionToolbarIconButton {
        let btn = ExtensionToolbarIconButton(item: item, isDark: currentTheme.prefersLightInk)
        wireCallbacks(on: btn)
        return btn
    }

    private func wireCallbacks(on btn: ExtensionToolbarIconButton) {
        let item = btn.item
        btn.onLeftClick = { [weak self, weak btn] in
            guard let self, let btn else { return }
            self.onClickExtension?(item, btn)
        }
        btn.onManage = { [weak self, weak btn] in
            guard let self, let btn else { return }
            self.onManageExtension?(item, btn)
        }
        btn.onRemove = { [weak self] in
            self?.onRemoveExtension?(item.id)
        }
        btn.onOpenStore = { [weak self] in
            self?.onOpenChromeWebStore?()
        }
        btn.onCustomizeToolbar = { [weak self] in
            self?.onCustomizeToolbar?()
        }
        btn.onEdit = { [weak self, weak btn] in
            if let btn { self?.onEditExtension?(btn.item) }
        }
        btn.contextMenuProvider = { [weak self] in
            self?.contextMenuProvider?(item.id) ?? []
        }
        btn.onTriggerContextMenuItem = { [weak self] menuItemID in
            self?.onTriggerContextMenuItem?(item.id, menuItemID)
        }
    }

    func update(extensions newExtensions: [BrowserExtensionItem], animated: Bool = false) {
        guard dragSession == nil else { return }
        flushPendingDropCleanup()

        let enabled = newExtensions.filter { $0.enabled }
        allExtensionsByID = Dictionary(uniqueKeysWithValues: enabled.map { ($0.id, $0) })
        let resolved = resolvePersistedLayout(for: enabled)

        for zone in ExtensionToolbarZone.standaloneZones {
            let ids = resolved.standalone[zone.rawValue] ?? []
            let items = ids.compactMap { allExtensionsByID[$0] }
            capsules[zone]?.update(extensions: items, animated: animated)
            capsules[zone]?.apply(theme: currentTheme, animated: false)
        }

        for zone in ExtensionToolbarZone.mergedGroupZones {
            guard let grp = mergedGroups[zone] else { continue }
            let tokens = resolved.mergedTokens[zone.rawValue] ?? []
            if grp.updateMergedExtensionsInPlace(itemsByID: allExtensionsByID, tokenOrder: tokens) {
                continue
            }
            var extButtons: [ExtensionToolbarIconButton] = []
            for token in tokens where token.hasPrefix("ext:") {
                let id = String(token.dropFirst("ext:".count))
                guard let item = allExtensionsByID[id] else { continue }
                // Keep the icon that is already there so an add/remove elsewhere slides it instead of rebuilding it.
                if let kept = grp.anchorExtensionButton(forExtensionID: id) as? ExtensionToolbarIconButton {
                    kept.update(item: item)
                    extButtons.append(kept)
                } else {
                    extButtons.append(makeWiredExtensionButton(for: item))
                }
            }
            grp.setMergedExtensions(extButtons, tokenOrder: tokens, animated: animated)
        }
    }

    func apply(theme: AdaptiveChromeTheme, animated: Bool) {
        currentTheme = theme
        for cap in allCapsules {
            cap.apply(theme: theme, animated: animated)
        }
        dragSession?.floatingView?.apply(theme: theme)
    }

    func isHiddenFromToolbar(_ id: String) -> Bool {
        hiddenFromToolbarIDs.contains(id)
    }

    func setHiddenFromToolbar(_ hidden: Bool, forExtensionID id: String) {
        if hidden {
            hiddenFromToolbarIDs.insert(id)
        } else {
            hiddenFromToolbarIDs.remove(id)
        }
        persistLayout()
        let items = Array(allExtensionsByID.values)
        update(extensions: items, animated: true)
        onLayoutNeedsUpdate?(true)
    }

    func resetLayoutToDefault() {
        hiddenFromToolbarIDs.removeAll()
        UserDefaults.standard.removeObject(forKey: layoutDefaultsKey)
        if !isPrivate {
            UserDefaults.standard.removeObject(forKey: Self.v2LayoutDefaultsKey)
            UserDefaults.standard.removeObject(forKey: Self.legacyOrderDefaultsKey)
        }
        let items = Array(allExtensionsByID.values).sorted { $0.name.localizedCaseInsensitiveCompare($1.name) == .orderedAscending }
        update(extensions: items, animated: true)
        persistLayout()
        onLayoutNeedsUpdate?(true)
    }

    func setCustomizeJiggle(_ active: Bool) {
        var phaseOffset = 0.08
        for cap in allCapsules {
            cap.setCustomizeJiggle(active, basePhase: phaseOffset)
            phaseOffset += 0.14
        }
    }

    /// Gap opened while a Customize Toolbar tile is dragged over the toolbar; a drop lands in it.
    private var sheetDropPreview: (zone: ExtensionToolbarZone, index: Int)?

    func previewSheetDrop(atWindowPoint ptInWindow: NSPoint?) {
        guard dragSession == nil, let landmarks = landmarkProvider?() else { return }
        var next: (zone: ExtensionToolbarZone, index: Int)?
        if let pt = ptInWindow {
            let cursor = landmarks.toolbarView.convert(pt, from: nil)
            if !isPointOutsideToolbar(cursor, toolbarBounds: landmarks.toolbarView.bounds) {
                let zone = resolveTargetZone(cursorX: cursor.x, currentZone: sheetDropPreview?.zone ?? .leftOfAddressBar,
                                             landmarks: landmarks)
                let current = sheetDropPreview?.zone == zone ? sheetDropPreview?.index : nil
                next = (zone, insertionIndex(in: zone, atWindowPoint: pt, currentIndex: current))
            }
        }
        if next?.zone == sheetDropPreview?.zone && next?.index == sheetDropPreview?.index { return }
        if let prev = sheetDropPreview, prev.zone != next?.zone {
            setPlaceholder(nil, in: prev.zone, animated: true)
        }
        if let next { setPlaceholder(next.index, in: next.zone, animated: true) }
        sheetDropPreview = next
        onLayoutNeedsUpdate?(true)
    }

    func placeExtensionFromSheet(_ item: BrowserExtensionItem, atWindowPoint ptInWindow: NSPoint) {
        allExtensionsByID[item.id] = item
        hiddenFromToolbarIDs.remove(item.id)
        let preview = sheetDropPreview
        sheetDropPreview = nil

        // Remove from any previous standalone or merged slot first
        for zone in ExtensionToolbarZone.standaloneZones {
            if let cap = capsules[zone], cap.extensions.contains(where: { $0.id == item.id }) {
                cap.update(extensions: cap.extensions.filter { $0.id != item.id }, animated: true)
            }
        }
        for zone in ExtensionToolbarZone.mergedGroupZones {
            if let grp = mergedGroups[zone],
               let btn = grp.anchorExtensionButton(forExtensionID: item.id) as? ExtensionToolbarIconButton {
                _ = grp.detachMergedExtensionButton(btn)
            }
        }

        let targetZone: ExtensionToolbarZone
        let targetIndex: Int
        if let preview {
            // Land in the gap already open, which has the icon's width, so nothing around it moves.
            targetZone = preview.zone
            targetIndex = preview.index
        } else if let landmarks = landmarkProvider?() {
            let cursorInToolbar = landmarks.toolbarView.convert(ptInWindow, from: nil)
            targetZone = resolveTargetZone(cursorX: cursorInToolbar.x, currentZone: .leftOfAddressBar, landmarks: landmarks)
            targetIndex = insertionIndex(in: targetZone, atWindowPoint: ptInWindow, currentIndex: nil)
        } else {
            targetZone = .leftOfAddressBar
            targetIndex = 0
        }

        let btn = makeWiredExtensionButton(for: item)
        if targetZone.isMergedGroup, let grp = mergedGroups[targetZone] {
            grp.insertMergedExtensionButton(btn, atVisibleIndex: targetIndex)
        } else {
            let destCap = capsule(for: targetZone)
            destCap.insertDetachedButton(btn, at: targetIndex, animated: preview == nil)
            destCap.apply(theme: currentTheme, animated: false)
        }
        ToolbarItemMotion.popIn(btn)

        persistLayout()
        onLayoutNeedsUpdate?(true)
        onToolbarItemsDidChange?()
    }

    // MARK: - Persistence (Standalone Zones + Interleaved Merged Group Slot Orders + Hidden IDs)

    func resolvePersistedLayout(for items: [BrowserExtensionItem]) -> PersistedToolbarLayout {
        var standalone: [String: [String]] = [:]
        var mergedTokens: [String: [String]] = [:]
        for zone in ExtensionToolbarZone.standaloneZones { standalone[zone.rawValue] = [] }
        for zone in ExtensionToolbarZone.mergedGroupZones { mergedTokens[zone.rawValue] = [] }

        guard !items.isEmpty else {
            hiddenFromToolbarIDs.removeAll()
            return PersistedToolbarLayout(standalone: standalone, mergedTokens: mergedTokens, hidden: [])
        }

        let validIDs = Set(items.map(\.id))
        var placed = Set<String>()
        var resolvedHidden = Set<String>()

        if let data = UserDefaults.standard.data(forKey: layoutDefaultsKey),
           let decoded = try? JSONDecoder().decode(PersistedToolbarLayout.self, from: data) {
            if let savedHidden = decoded.hidden {
                for id in savedHidden where validIDs.contains(id) {
                    resolvedHidden.insert(id)
                }
            }
            for zone in ExtensionToolbarZone.standaloneZones {
                let ids = decoded.standalone[zone.rawValue] ?? []
                for id in ids where validIDs.contains(id) && !resolvedHidden.contains(id) && !placed.contains(id) {
                    standalone[zone.rawValue, default: []].append(id)
                    placed.insert(id)
                }
            }
            for zone in ExtensionToolbarZone.mergedGroupZones {
                let rawTokens = decoded.mergedTokens[zone.rawValue] ?? []
                var cleanTokens: [String] = []
                for token in rawTokens {
                    if token.hasPrefix("native:") {
                        cleanTokens.append(token)
                    } else if token.hasPrefix("ext:") {
                        let id = String(token.dropFirst("ext:".count))
                        if validIDs.contains(id) && !resolvedHidden.contains(id) && !placed.contains(id) {
                            cleanTokens.append(token)
                            placed.insert(id)
                        }
                    }
                }
                mergedTokens[zone.rawValue] = cleanTokens
            }
        } else if !isPrivate,
                  let data = UserDefaults.standard.data(forKey: Self.v2LayoutDefaultsKey),
                  let decoded = try? JSONDecoder().decode([String: [String]].self, from: data) {
            for zone in ExtensionToolbarZone.standaloneZones {
                let ids = decoded[zone.rawValue] ?? []
                for id in ids where validIDs.contains(id) && !placed.contains(id) {
                    standalone[zone.rawValue, default: []].append(id)
                    placed.insert(id)
                }
            }
        } else if !isPrivate,
                  let legacyOrder = UserDefaults.standard.stringArray(forKey: Self.legacyOrderDefaultsKey), !legacyOrder.isEmpty {
            for id in legacyOrder where validIDs.contains(id) && !placed.contains(id) {
                standalone[ExtensionToolbarZone.leftOfAddressBar.rawValue, default: []].append(id)
                placed.insert(id)
            }
        }

        hiddenFromToolbarIDs = resolvedHidden

        for item in items where !placed.contains(item.id) && !resolvedHidden.contains(item.id) {
            standalone[ExtensionToolbarZone.leftOfAddressBar.rawValue, default: []].append(item.id)
            placed.insert(item.id)
        }
        return PersistedToolbarLayout(
            standalone: standalone,
            mergedTokens: mergedTokens,
            hidden: Array(resolvedHidden).sorted()
        )
    }

    private func persistLayout() {
        var standalone: [String: [String]] = [:]
        var mergedTokens: [String: [String]] = [:]
        for zone in ExtensionToolbarZone.standaloneZones {
            standalone[zone.rawValue] = capsules[zone]?.extensions.map(\.id) ?? []
        }
        for zone in ExtensionToolbarZone.mergedGroupZones {
            mergedTokens[zone.rawValue] = mergedGroups[zone]?.orderedSlotTokens() ?? []
        }
        let payload = PersistedToolbarLayout(
            standalone: standalone,
            mergedTokens: mergedTokens,
            hidden: Array(hiddenFromToolbarIDs).sorted()
        )
        if let data = try? JSONEncoder().encode(payload) {
            UserDefaults.standard.set(data, forKey: layoutDefaultsKey)
        }
        NotificationCenter.default.post(
            name: Self.layoutDidChangeNotification,
            object: self,
            userInfo: ["isPrivate": isPrivate]
        )
    }

    // MARK: - Free Drag & Drop Across Standalone Zones & Merged Liquid Glass Button Groups

    func beginDragIfHit(_ event: NSEvent) -> Bool {
        flushPendingDropCleanup()
        let ptInWindow = event.locationInWindow

        // 1. Check standalone extension capsules
        for zone in ExtensionToolbarZone.standaloneZones {
            guard let cap = capsules[zone], !cap.isHidden,
                  let hit = cap.hitButton(atWindowPoint: ptInWindow) else { continue }
            startTrackingHit(button: hit.button, zone: zone, index: hit.index, ptInWindow: ptInWindow)
            return true
        }

        // 2. Check extensions merged inside native Liquid Glass button groups
        for zone in ExtensionToolbarZone.mergedGroupZones {
            guard let grp = mergedGroups[zone], !grp.isHidden,
                  let hit = grp.hitMergedExtensionButton(atWindowPoint: ptInWindow) else { continue }
            startTrackingHit(button: hit.button, zone: zone, index: hit.visibleIndex, ptInWindow: ptInWindow)
            return true
        }

        return false
    }

    private func startTrackingHit(
        button: ExtensionToolbarIconButton,
        zone: ExtensionToolbarZone,
        index: Int,
        ptInWindow: NSPoint
    ) {
        let btnFrameInWin = button.convert(button.bounds, to: nil)
        let cursorOffset = NSPoint(
            x: ptInWindow.x - btnFrameInWin.midX,
            y: ptInWindow.y - btnFrameInWin.midY
        )
        dragSession = DragSession(
            item: button.item,
            originZone: zone,
            originIndex: index,
            currentZone: zone,
            currentIndex: index,
            startWindowPoint: ptInWindow,
            cursorOffset: cursorOffset,
            hasStartedDragging: false,
            isOutsideToolbar: false,
            isRemovalArmed: false,
            armRemovalWork: nil,
            candidateButton: button,
            detachedButton: nil,
            floatingView: nil,
            landmarks: nil
        )
    }

    func isPointOutsideToolbar(_ cursorInToolbar: NSPoint, toolbarBounds: NSRect) -> Bool {
        let margin: CGFloat = 28.0
        return cursorInToolbar.y < (toolbarBounds.minY - margin) ||
               cursorInToolbar.y > (toolbarBounds.maxY + margin) ||
               cursorInToolbar.x < (toolbarBounds.minX - margin) ||
               cursorInToolbar.x > (toolbarBounds.maxX + margin)
    }

    private func cancelOutsideRemovalTimers(in session: inout DragSession) {
        session.armRemovalWork?.cancel()
        session.armRemovalWork = nil
    }

    private func scheduleOutsideRemovalTimers(for extensionID: String) {
        guard var session = dragSession, session.item.id == extensionID else { return }
        cancelOutsideRemovalTimers(in: &session)

        let armWork = DispatchWorkItem { [weak self] in
            guard let self, var active = self.dragSession,
                  active.item.id == extensionID,
                  active.hasStartedDragging,
                  active.isOutsideToolbar else { return }
            active.isRemovalArmed = true
            self.dragSession = active
            NSCursor.disappearingItem.set()
            active.floatingView?.setMarkedForRemoval(true)
        }

        session.armRemovalWork = armWork
        dragSession = session

        DispatchQueue.main.asyncAfter(deadline: .now() + 0.22, execute: armWork)
    }

    private func performRemovalFromToolbar(session: DragSession) {
        var mutable = session
        cancelOutsideRemovalTimers(in: &mutable)
        dragSession = nil
        NSCursor.arrow.set()

        for zone in ExtensionToolbarZone.allCases {
            setPlaceholder(nil, in: zone, animated: true)
        }

        hiddenFromToolbarIDs.insert(session.item.id)
        persistLayout()
        onLayoutNeedsUpdate?(true)
        onToolbarItemsDidChange?()

        if let floating = session.floatingView {
            floating.animateRemovePoof { [weak floating] in
                floating?.removeFromSuperview()
            }
        }
    }

    private func setPlaceholder(_ index: Int?, in zone: ExtensionToolbarZone, animated: Bool) {
        if zone.isMergedGroup {
            mergedGroups[zone]?.setPlaceholderVisibleIndex(index, animated: animated)
        } else {
            capsules[zone]?.setPlaceholderIndex(index, animated: animated)
        }
    }

    private func insertionIndex(in zone: ExtensionToolbarZone, atWindowPoint ptInWindow: NSPoint, currentIndex: Int?) -> Int {
        if zone.isMergedGroup {
            return mergedGroups[zone]?.insertionVisibleIndex(forWindowPoint: ptInWindow, currentVisibleIndex: currentIndex) ?? 0
        } else {
            return capsules[zone]?.insertionIndex(forWindowPoint: ptInWindow, currentIndex: currentIndex) ?? 0
        }
    }

    func continueDrag(_ event: NSEvent) {
        guard var session = dragSession else { return }
        let ptInWindow = event.locationInWindow

        if !session.hasStartedDragging {
            let dist = hypot(ptInWindow.x - session.startWindowPoint.x, ptInWindow.y - session.startWindowPoint.y)
            guard dist > 4.0 else { return }

            guard let landmarks = landmarkProvider?() else { return }
            onDragWillBegin?()

            let detached: ExtensionToolbarIconButton?
            if session.originZone.isMergedGroup, let grp = mergedGroups[session.originZone], let cand = session.candidateButton {
                let detachedIdx = grp.detachMergedExtensionButton(cand) ?? session.originIndex
                session.currentIndex = detachedIdx
                grp.setPlaceholderVisibleIndex(detachedIdx, animated: false)
                detached = cand
            } else {
                let originCap = capsule(for: session.originZone)
                detached = originCap.detachButton(at: session.originIndex)
                originCap.setPlaceholderIndex(session.originIndex, animated: false)
            }

            let floating = FloatingDraggedExtensionView(item: session.item, theme: currentTheme)
            let overlay = landmarks.overlayHostView
            let centerInOverlay = overlay.convert(
                NSPoint(x: ptInWindow.x - session.cursorOffset.x, y: ptInWindow.y - session.cursorOffset.y),
                from: nil
            )
            floating.frame = NSRect(
                x: round(centerInOverlay.x - 18.0),
                y: round(centerInOverlay.y - 18.0),
                width: 36.0,
                height: 36.0
            )
            overlay.addSubview(floating)
            floating.animateLiftIn()

            session.hasStartedDragging = true
            session.detachedButton = detached
            session.floatingView = floating
            session.landmarks = landmarks
            dragSession = session

            onLayoutNeedsUpdate?(false)
        }

        guard var active = dragSession,
              let landmarks = active.landmarks,
              let floating = active.floatingView else { return }

        // Free 2D tracking across the window
        let overlay = landmarks.overlayHostView
        let rawCenter = overlay.convert(
            NSPoint(x: ptInWindow.x - active.cursorOffset.x, y: ptInWindow.y - active.cursorOffset.y),
            from: nil
        )
        let clampedCenterX = max(20.0, min(overlay.bounds.width - 20.0, rawCenter.x))
        let clampedCenterY = max(20.0, min(overlay.bounds.height - 20.0, rawCenter.y))
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        floating.frame.origin = NSPoint(
            x: round(clampedCenterX - floating.bounds.width * 0.5),
            y: round(clampedCenterY - floating.bounds.height * 0.5)
        )
        CATransaction.commit()

        let cursorInToolbar = landmarks.toolbarView.convert(ptInWindow, from: nil)
        let outside = isPointOutsideToolbar(cursorInToolbar, toolbarBounds: landmarks.toolbarView.bounds)

        if outside {
            if !active.isOutsideToolbar {
                active.isOutsideToolbar = true
                active.isRemovalArmed = false
                dragSession = active
                setPlaceholder(nil, in: active.currentZone, animated: true)
                onLayoutNeedsUpdate?(true)
                scheduleOutsideRemovalTimers(for: active.item.id)
            }
            return
        }

        if active.isOutsideToolbar {
            cancelOutsideRemovalTimers(in: &active)
            active.isOutsideToolbar = false
            active.isRemovalArmed = false
            NSCursor.arrow.set()
            floating.setMarkedForRemoval(false)
            let targetZone = resolveTargetZone(cursorX: cursorInToolbar.x, currentZone: active.currentZone, landmarks: landmarks)
            let targetIndex = insertionIndex(in: targetZone, atWindowPoint: ptInWindow, currentIndex: nil)
            active.currentZone = targetZone
            active.currentIndex = targetIndex
            dragSession = active
            setPlaceholder(targetIndex, in: targetZone, animated: true)
            onLayoutNeedsUpdate?(true)
            return
        }

        let targetZone = resolveTargetZone(cursorX: cursorInToolbar.x, currentZone: active.currentZone, landmarks: landmarks)
        let targetIndex = insertionIndex(
            in: targetZone,
            atWindowPoint: ptInWindow,
            currentIndex: (targetZone == active.currentZone) ? active.currentIndex : nil
        )

        if targetZone != active.currentZone || targetIndex != active.currentIndex {
            let prevZone = active.currentZone
            active.currentZone = targetZone
            active.currentIndex = targetIndex
            dragSession = active

            if prevZone != targetZone {
                setPlaceholder(nil, in: prevZone, animated: true)
            }
            setPlaceholder(targetIndex, in: targetZone, animated: true)
            onLayoutNeedsUpdate?(true)
        }
    }

    func endDrag(_ event: NSEvent) {
        guard var session = dragSession else { return }
        cancelOutsideRemovalTimers(in: &session)
        dragSession = nil
        NSCursor.arrow.set()

        if !session.hasStartedDragging {
            if let candidate = session.candidateButton {
                let ptInBtn = candidate.convert(event.locationInWindow, from: nil)
                if candidate.bounds.contains(ptInBtn) {
                    onClickExtension?(session.item, candidate)
                }
            }
            return
        }

        if session.isOutsideToolbar {
            if session.isRemovalArmed {
                performRemovalFromToolbar(session: session)
            } else {
                session.floatingView?.setMarkedForRemoval(false)
                setPlaceholder(session.originIndex, in: session.originZone, animated: true)
                onLayoutNeedsUpdate?(true)
                commitDrop(session: session, targetZone: session.originZone, targetIndex: session.originIndex)
            }
            return
        }

        commitDrop(session: session, targetZone: session.currentZone, targetIndex: session.currentIndex)
    }

    func cancelDrag() {
        guard var session = dragSession else { return }
        cancelOutsideRemovalTimers(in: &session)
        dragSession = nil
        NSCursor.arrow.set()
        guard session.hasStartedDragging else { return }

        session.floatingView?.setMarkedForRemoval(false)
        if session.currentZone != session.originZone {
            setPlaceholder(nil, in: session.currentZone, animated: true)
        }
        setPlaceholder(session.originIndex, in: session.originZone, animated: true)
        onLayoutNeedsUpdate?(true)
        commitDrop(session: session, targetZone: session.originZone, targetIndex: session.originIndex)
    }

    private func commitDrop(session: DragSession, targetZone: ExtensionToolbarZone, targetIndex: Int) {
        for zone in ExtensionToolbarZone.allCases where zone != targetZone {
            setPlaceholder(nil, in: zone, animated: true)
        }

        let btn = session.detachedButton ?? makeWiredExtensionButton(for: session.item)
        wireCallbacks(on: btn)
        btn.isHidden = true

        if targetZone.isMergedGroup, let grp = mergedGroups[targetZone] {
            grp.insertMergedExtensionButton(btn, atVisibleIndex: targetIndex)
        } else {
            let destCap = capsule(for: targetZone)
            destCap.insertDetachedButton(btn, at: targetIndex)
            destCap.apply(theme: currentTheme, animated: false)
        }

        persistLayout()
        onLayoutNeedsUpdate?(true)

        // Force layout so we read the exact settled destination rect in overlay coordinates
        session.landmarks?.overlayHostView.layoutSubtreeIfNeeded()

        guard let floating = session.floatingView,
              let overlay = session.landmarks?.overlayHostView else {
            btn.isHidden = false
            return
        }

        let destRectInOverlay: NSRect
        if targetZone.isMergedGroup, let grp = mergedGroups[targetZone],
           let r = grp.mergedExtensionRect(forExtensionID: session.item.id, in: overlay) {
            destRectInOverlay = r
        } else {
            destRectInOverlay = capsule(for: targetZone).slotRect(in: overlay, forIndex: targetIndex)
        }

        let targetOrigin = NSPoint(
            x: round(destRectInOverlay.midX - floating.bounds.width * 0.5),
            y: round(destRectInOverlay.midY - floating.bounds.height * 0.5)
        )

        let finish: () -> Void = { [weak btn, weak floating] in
            btn?.isHidden = false
            floating?.removeFromSuperview()
        }
        pendingDropCleanup = finish

        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.18
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            floating.animator().frame.origin = targetOrigin
            floating.animateSettleOut(duration: 0.18)
        }, completionHandler: { [weak self] in
            if self?.pendingDropCleanup != nil {
                self?.pendingDropCleanup = nil
                finish()
            }
        })
    }

    private func flushPendingDropCleanup() {
        if let cleanup = pendingDropCleanup {
            pendingDropCleanup = nil
            cleanup()
        }
    }

    func resolveTargetZone(
        cursorX: CGFloat,
        currentZone: ExtensionToolbarZone,
        landmarks: ToolbarExtensionLandmarks
    ) -> ExtensionToolbarZone {
        let sidebarVisible = !landmarks.sidebarView.isHidden && landmarks.sidebarView.frame.width > 1.0
        let bfVisible = !landmarks.backForwardView.isHidden && landmarks.backForwardView.frame.width > 1.0
        let rightFrame = landmarks.rightActionsView.frame
        let addrMidX = landmarks.addressBarView.frame.midX

        // 1. Right Actions Group (`[Downloads | Share | + | Tab Overview]`):
        //    Merges directly inside this Liquid Glass pill whenever cursor is over it (all the way to right edge).
        let rightEnterX = (currentZone == .inRightActionsGroup) ? (rightFrame.minX - 8.0) : (rightFrame.minX - 2.0)
        if cursorX >= rightEnterX {
            return .inRightActionsGroup
        }

        // 2. Sidebar Group (`[Sidebar | ⌄]`):
        if sidebarVisible {
            let sbFrame = landmarks.sidebarView.frame
            let sbExitX = (currentZone == .inSidebarGroup) ? (sbFrame.maxX + 8.0) : (sbFrame.maxX - 2.0)
            if cursorX <= sbExitX {
                return .inSidebarGroup
            }
        }

        // 3. Back/Forward Group (`[ < | > ]`) & standalone `afterSidebar` zone between Sidebar and Back/Forward:
        if bfVisible {
            let bfFrame = landmarks.backForwardView.frame
            let bfLeftCut = (currentZone == .inBackForwardGroup) ? (bfFrame.minX - 8.0) : (bfFrame.minX + 2.0)
            let bfRightCut = (currentZone == .inBackForwardGroup) ? (bfFrame.maxX + 8.0) : (bfFrame.maxX - 2.0)
            if cursorX < bfLeftCut {
                return .afterSidebar
            }
            if cursorX <= bfRightCut {
                return .inBackForwardGroup
            }
        }

        // 4. Standalone Left-of-Address-Bar vs Right-of-Address-Bar capsules (6pt hysteresis across address midpoint)
        let h: CGFloat = 6.0
        let addrCut = (currentZone == .rightOfAddressBar || currentZone == .inRightActionsGroup || currentZone == .trailing)
            ? (addrMidX - h)
            : (addrMidX + h)
        return cursorX < addrCut ? .leftOfAddressBar : .rightOfAddressBar
    }
}

/// Native macOS 27.3 Liquid Glass Extensions toolbar capsule (`36 pt` tall, `cornerRadius = 18 pt`),
/// representing one standalone placement zone on the toolbar (automatically hidden at width `0` when empty).
final class ExtensionsToolbarCapsuleView: NSView {
    let zone: ExtensionToolbarZone
    var onClickExtension: ((BrowserExtensionItem, NSView) -> Void)?
    var onManageExtension: ((BrowserExtensionItem, NSView) -> Void)?
    var onEditExtension: ((BrowserExtensionItem) -> Void)?
    var onRemoveExtension: ((String) -> Void)?
    var onOpenChromeWebStore: (() -> Void)?
    var onCustomizeToolbar: (() -> Void)?
    var contextMenuProvider: ((String) -> [BrowserExtensionContextMenuItem])?
    var onTriggerContextMenuItem: ((String, String) -> Void)?

    private let glassView: AdaptiveGlassSurfaceView
    private let sdrOutlineView = PassthroughSDROutlineView(cornerRadius: SafariMetrics.glassButtonCornerRadius)
    private let iconsHostView = FlippedExtensionsHostView()
    private var iconButtons: [ExtensionToolbarIconButton] = []
    private(set) var extensions: [BrowserExtensionItem] = []
    private(set) var placeholderIndex: Int?
    private var isDarkMode: Bool = false
    private var pendingTheme: AdaptiveChromeTheme?

    private let slotWidth: CGFloat = 32.0
    private let horizontalPadding: CGFloat = 4.0

    var requiredWidth: CGFloat {
        let totalSlots = iconButtons.count + (placeholderIndex != nil ? 1 : 0)
        guard totalSlots > 0 else { return 0.0 }
        return horizontalPadding * 2.0 + CGFloat(totalSlots) * slotWidth
    }

    override var mouseDownCanMoveWindow: Bool { false }

    init(zone: ExtensionToolbarZone = .leftOfAddressBar) {
        self.zone = zone
        self.glassView = AdaptiveGlassSurfaceView(
            cornerRadius: SafariMetrics.glassButtonCornerRadius,
            interactive: false
        )
        super.init(frame: .zero)
        setupHierarchy()
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    private func setupHierarchy() {
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.masksToBounds = false
        isHidden = true

        glassView.translatesAutoresizingMaskIntoConstraints = false
        addSubview(glassView)
        NSLayoutConstraint.activate([
            glassView.leadingAnchor.constraint(equalTo: leadingAnchor),
            glassView.trailingAnchor.constraint(equalTo: trailingAnchor),
            glassView.topAnchor.constraint(equalTo: topAnchor),
            glassView.bottomAnchor.constraint(equalTo: bottomAnchor)
        ])
        addSubview(sdrOutlineView)
        NSLayoutConstraint.activate([
            sdrOutlineView.leadingAnchor.constraint(equalTo: leadingAnchor),
            sdrOutlineView.trailingAnchor.constraint(equalTo: trailingAnchor),
            sdrOutlineView.topAnchor.constraint(equalTo: topAnchor),
            sdrOutlineView.bottomAnchor.constraint(equalTo: bottomAnchor)
        ])

        iconsHostView.translatesAutoresizingMaskIntoConstraints = false
        iconsHostView.wantsLayer = true
        iconsHostView.layer?.masksToBounds = false
        // Place iconsHostView as an unclipped sibling ABOVE glassView so top-right notification badges
        // (e.g. Bitwarden's red "5" circle) never clip against NSGlassEffectView's 18pt corner mask.
        addSubview(iconsHostView)
        NSLayoutConstraint.activate([
            iconsHostView.leadingAnchor.constraint(equalTo: leadingAnchor),
            iconsHostView.trailingAnchor.constraint(equalTo: trailingAnchor),
            iconsHostView.topAnchor.constraint(equalTo: topAnchor),
            iconsHostView.bottomAnchor.constraint(equalTo: bottomAnchor)
        ])
    }

    override func layout() {
        super.layout()
        layoutButtons(animated: false)
    }

    fileprivate func makeButton(for item: BrowserExtensionItem) -> ExtensionToolbarIconButton {
        let btn = ExtensionToolbarIconButton(item: item, isDark: isDarkMode)
        wireButtonCallbacks(btn)
        return btn
    }

    private func wireButtonCallbacks(_ btn: ExtensionToolbarIconButton) {
        let extID = btn.item.id
        btn.onLeftClick = { [weak self, weak btn] in
            guard let self, let btn else { return }
            self.onClickExtension?(btn.item, btn)
        }
        btn.onManage = { [weak self, weak btn] in
            guard let self, let btn else { return }
            self.onManageExtension?(btn.item, btn)
        }
        btn.onRemove = { [weak self] in
            self?.onRemoveExtension?(extID)
        }
        btn.onOpenStore = { [weak self] in
            self?.onOpenChromeWebStore?()
        }
        btn.onCustomizeToolbar = { [weak self] in
            self?.onCustomizeToolbar?()
        }
        btn.onEdit = { [weak self, weak btn] in
            if let btn { self?.onEditExtension?(btn.item) }
        }
        btn.contextMenuProvider = { [weak self] in
            self?.contextMenuProvider?(extID) ?? []
        }
        btn.onTriggerContextMenuItem = { [weak self] menuItemID in
            self?.onTriggerContextMenuItem?(extID, menuItemID)
        }
    }

    func setCustomizeJiggle(_ active: Bool, basePhase: Double = 0.0) {
        for (idx, btn) in iconButtons.enumerated() {
            btn.setCustomizeWiggle(active, phase: basePhase + Double(idx) * 0.14)
        }
    }

    func update(extensions newExtensions: [BrowserExtensionItem], animated: Bool = false) {
        if placeholderIndex == nil,
           iconButtons.count == newExtensions.count,
           zip(iconButtons, newExtensions).allSatisfy({ $0.0.item.id == $0.1.id }) {
            self.extensions = newExtensions
            for (btn, item) in zip(iconButtons, newExtensions) {
                btn.update(item: item)
            }
            syncHiddenState()
            return
        }

        if animated, placeholderIndex == nil, window?.isVisible == true, !MotionPreference.reduced {
            // Add/remove: icons that stay slide to their new slots, new ones pop in, removed ones fade out.
            var kept = Dictionary(iconButtons.map { ($0.item.id, $0) }, uniquingKeysWith: { a, _ in a })
            var next: [ExtensionToolbarIconButton] = []
            var added: [ExtensionToolbarIconButton] = []
            for item in newExtensions {
                if let btn = kept.removeValue(forKey: item.id) {
                    btn.update(item: item)
                    next.append(btn)
                } else {
                    let btn = makeButton(for: item)
                    iconsHostView.addSubview(btn)
                    next.append(btn)
                    added.append(btn)
                }
            }
            for gone in kept.values { ToolbarItemMotion.fadeOutAndRemove(gone) }
            self.extensions = newExtensions
            iconButtons = next
            syncHiddenState()
            for (idx, btn) in iconButtons.enumerated() where added.contains(where: { $0 === btn }) {
                btn.frame = slotFrame(forIndex: idx)
            }
            layoutButtons(animated: true)
            added.forEach { ToolbarItemMotion.popIn($0) }
            return
        }

        placeholderIndex = nil
        self.extensions = newExtensions

        for btn in iconButtons {
            btn.removeFromSuperview()
        }
        iconButtons.removeAll()

        for item in newExtensions {
            let btn = makeButton(for: item)
            iconsHostView.addSubview(btn)
            iconButtons.append(btn)
        }

        syncHiddenState()
        layoutButtons(animated: false)
    }

    private func syncHiddenState() {
        let totalSlots = iconButtons.count + (placeholderIndex != nil ? 1 : 0)
        let shouldHide = (totalSlots == 0)
        isHidden = shouldHide
        if !shouldHide, let pending = pendingTheme {
            pendingTheme = nil
            apply(theme: pending, animated: false)
        }
    }

    func slotFrame(forIndex index: Int) -> NSRect {
        NSRect(
            x: horizontalPadding + CGFloat(index) * slotWidth,
            y: 0,
            width: slotWidth,
            height: SafariMetrics.glassButtonSize
        )
    }

    private func layoutButtons(animated: Bool) {
        let pIdx = placeholderIndex
        if animated {
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.18
                ctx.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                for (idx, btn) in iconButtons.enumerated() {
                    let visualSlot = (pIdx != nil && idx >= pIdx!) ? (idx + 1) : idx
                    btn.animator().frame = slotFrame(forIndex: visualSlot)
                }
            }
        } else {
            for (idx, btn) in iconButtons.enumerated() {
                let visualSlot = (pIdx != nil && idx >= pIdx!) ? (idx + 1) : idx
                let target = slotFrame(forIndex: visualSlot)
                // Only real moves: `layout()` runs this on every pass (the capsule's width animating as a placeholder
                // opens), and re-assigning an unchanged frame cut the icons' running slide short.
                if btn.frame != target { btn.frame = target }
            }
        }
    }

    func hitButton(atWindowPoint ptInWindow: NSPoint) -> (button: ExtensionToolbarIconButton, index: Int)? {
        guard !isHidden, !iconButtons.isEmpty else { return nil }
        let ptInSelf = convert(ptInWindow, from: nil)
        guard bounds.contains(ptInSelf) else { return nil }
        let idx = max(0, min(iconButtons.count - 1, Int(floor((ptInSelf.x - horizontalPadding) / slotWidth))))
        return (iconButtons[idx], idx)
    }

    func detachButton(at index: Int) -> ExtensionToolbarIconButton? {
        guard iconButtons.indices.contains(index), extensions.indices.contains(index) else { return nil }
        let btn = iconButtons.remove(at: index)
        extensions.remove(at: index)
        btn.removeFromSuperview()
        syncHiddenState()
        return btn
    }

    func insertDetachedButton(_ button: ExtensionToolbarIconButton, at rawIndex: Int, animated: Bool = false) {
        let clamped = max(0, min(iconButtons.count, rawIndex))
        placeholderIndex = nil
        button.translatesAutoresizingMaskIntoConstraints = true
        wireButtonCallbacks(button)
        iconsHostView.addSubview(button)
        iconButtons.insert(button, at: clamped)
        extensions.insert(button.item, at: clamped)
        syncHiddenState()
        if animated, window?.isVisible == true, !MotionPreference.reduced {
            button.frame = slotFrame(forIndex: clamped)
            layoutButtons(animated: true)
        } else {
            layoutButtons(animated: false)
        }
    }

    func setPlaceholderIndex(_ index: Int?, animated: Bool) {
        let clamped = index.map { max(0, min(iconButtons.count, $0)) }
        guard placeholderIndex != clamped else { return }
        placeholderIndex = clamped
        syncHiddenState()
        layoutButtons(animated: animated)
    }

    func insertionIndex(forWindowPoint ptInWindow: NSPoint, currentIndex: Int?) -> Int {
        let count = iconButtons.count
        guard count > 0 else { return 0 }
        let ptInHost = iconsHostView.convert(ptInWindow, from: nil)
        let localX = ptInHost.x - horizontalPadding

        if let cur = currentIndex {
            let curSlot = slotFrame(forIndex: cur)
            if cur > 0 && ptInHost.x < curSlot.minX - 3.0 {
                let candidate = max(0, min(count, Int(floor(localX / slotWidth))))
                return min(cur - 1, candidate)
            }
            if cur < count && ptInHost.x > curSlot.maxX + 3.0 {
                let candidate = max(0, min(count, Int(floor(localX / slotWidth))))
                return max(cur + 1, candidate)
            }
            return cur
        }

        let raw = Int(round((localX - slotWidth * 0.5) / slotWidth))
        return max(0, min(count, raw))
    }

    func slotRect(in overlay: NSView, forIndex index: Int) -> NSRect {
        let local = slotFrame(forIndex: index)
        return iconsHostView.convert(local, to: overlay)
    }

    func apply(theme: AdaptiveChromeTheme, animated: Bool) {
        self.isDarkMode = theme.prefersLightInk
        if isHidden {
            pendingTheme = theme
            return
        }
        pendingTheme = nil
        let hdrDisabled = BrowserSettings.shared.isToolbarGlassHDRDisabled
        let resolvedTint: NSColor? = {
            if hdrDisabled {
                return theme.glassTintColor ?? (theme.prefersLightInk
                    ? NSColor(srgbRed: 0.28, green: 0.28, blue: 0.31, alpha: 0.42)
                    : NSColor.black.withAlphaComponent(0.065))
            }
            return theme.glassTintColor
        }()
        glassView.apply(
            prefersLightInk: theme.prefersLightInk,
            tintColor: resolvedTint,
            hdrDisabled: hdrDisabled,
            animated: animated
        )
        sdrOutlineView.apply(enabled: hdrDisabled, isDark: theme.prefersLightInk)
        for btn in iconButtons {
            btn.applyDarkMode(isDarkMode)
        }
    }

    func anchorButton(forExtensionID id: String) -> NSView? {
        iconButtons.first(where: { $0.item.id == id })
    }
}

// MARK: - Bare Floating Icon While Dragging Freely Across Toolbar (No Background Pill)

private final class FloatingDraggedExtensionView: NSView {
    private let iconImageView = NSImageView()
    private let badgeContainer = NSView()
    private let badgeLabel = NSTextField(labelWithString: "")
    private let item: BrowserExtensionItem
    private var isDarkMode: Bool = false

    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    init(item: BrowserExtensionItem, theme: AdaptiveChromeTheme) {
        self.item = item
        self.isDarkMode = theme.prefersLightInk
        super.init(frame: NSRect(x: 0, y: 0, width: 36, height: 36))
        setup()
        apply(theme: theme)
    }

    required init?(coder: NSCoder) { fatalError() }

    private func setup() {
        wantsLayer = true
        layer?.masksToBounds = false
        layer?.backgroundColor = NSColor.clear.cgColor
        layer?.zPosition = 500

        iconImageView.translatesAutoresizingMaskIntoConstraints = false
        iconImageView.imageScaling = .scaleProportionallyDown
        iconImageView.wantsLayer = true
        iconImageView.layer?.cornerRadius = 4.0
        iconImageView.layer?.cornerCurve = .continuous
        iconImageView.layer?.masksToBounds = true
        if let icon = item.icon {
            iconImageView.image = icon
        } else {
            iconImageView.image = AssetLoader.shared.symbol(named: "puzzlepiece.extension.fill", pointSize: 15.0, weight: .regular)
        }
        addSubview(iconImageView)

        badgeContainer.translatesAutoresizingMaskIntoConstraints = false
        badgeContainer.wantsLayer = true
        badgeContainer.layer?.cornerRadius = 6.5
        badgeContainer.layer?.cornerCurve = .continuous
        badgeContainer.layer?.masksToBounds = true
        badgeLabel.translatesAutoresizingMaskIntoConstraints = false
        badgeLabel.font = NSFont.systemFont(ofSize: 8.5, weight: .bold)
        badgeLabel.textColor = .white
        badgeLabel.alignment = .center
        badgeContainer.addSubview(badgeLabel)
        addSubview(badgeContainer)

        NSLayoutConstraint.activate([
            iconImageView.centerXAnchor.constraint(equalTo: centerXAnchor),
            iconImageView.centerYAnchor.constraint(equalTo: centerYAnchor),
            iconImageView.widthAnchor.constraint(equalToConstant: 18),
            iconImageView.heightAnchor.constraint(equalToConstant: 18),

            badgeContainer.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -3),
            badgeContainer.topAnchor.constraint(equalTo: topAnchor, constant: 3),
            badgeContainer.heightAnchor.constraint(equalToConstant: 13),
            badgeContainer.widthAnchor.constraint(greaterThanOrEqualToConstant: 13),

            badgeLabel.leadingAnchor.constraint(equalTo: badgeContainer.leadingAnchor, constant: 3),
            badgeLabel.trailingAnchor.constraint(equalTo: badgeContainer.trailingAnchor, constant: -3),
            badgeLabel.centerYAnchor.constraint(equalTo: badgeContainer.centerYAnchor)
        ])

        if let text = item.badgeText, !text.isEmpty {
            badgeLabel.stringValue = text
            badgeContainer.layer?.backgroundColor = (item.badgeColor ?? NSColor.systemRed).cgColor
            badgeContainer.isHidden = false
        } else {
            badgeContainer.isHidden = true
        }
    }

    func apply(theme: AdaptiveChromeTheme) {
        isDarkMode = theme.prefersLightInk
        if item.icon == nil {
            iconImageView.contentTintColor = isDarkMode ? .white : NSColor(white: 0.16, alpha: 1.0)
        }
    }

    private func centeredScaleTransform(_ scale: CGFloat) -> CATransform3D {
        let cx = bounds.midX
        let cy = bounds.midY
        var t = CATransform3DMakeTranslation(cx, cy, 0)
        t = CATransform3DScale(t, scale, scale, 1.0)
        t = CATransform3DTranslate(t, -cx, -cy, 0)
        return t
    }

    func animateLiftIn() {
        guard let layer else { return }
        let t = centeredScaleTransform(1.12)
        let anim = CABasicAnimation(keyPath: "transform")
        anim.preferFullRefreshRate()
        anim.fromValue = CATransform3DIdentity
        anim.toValue = t
        anim.duration = 0.14
        anim.timingFunction = CAMediaTimingFunction(name: .easeOut)
        layer.transform = t
        layer.add(anim, forKey: "liftScale")
    }

    func setMarkedForRemoval(_ marked: Bool) {
        guard let layer else { return }
        let targetTransform = centeredScaleTransform(marked ? 0.90 : 1.12)
        let targetOpacity: Float = marked ? 0.62 : 1.0

        let scaleAnim = CABasicAnimation(keyPath: "transform")
        scaleAnim.preferFullRefreshRate()
        scaleAnim.fromValue = layer.presentation()?.transform ?? layer.transform
        scaleAnim.toValue = targetTransform
        scaleAnim.duration = 0.14
        scaleAnim.timingFunction = CAMediaTimingFunction(name: .easeOut)
        layer.transform = targetTransform
        layer.add(scaleAnim, forKey: "removeCueScale")

        let fadeAnim = CABasicAnimation(keyPath: "opacity")
        fadeAnim.preferFullRefreshRate()
        fadeAnim.fromValue = layer.presentation()?.opacity ?? layer.opacity
        fadeAnim.toValue = targetOpacity
        fadeAnim.duration = 0.14
        layer.opacity = targetOpacity
        layer.add(fadeAnim, forKey: "removeCueOpacity")
    }

    func animateRemovePoof(completion: @escaping () -> Void) {
        guard let layer else {
            completion()
            return
        }
        CATransaction.begin()
        CATransaction.setCompletionBlock(completion)

        let targetTransform = centeredScaleTransform(0.25)
        let scaleAnim = CABasicAnimation(keyPath: "transform")
        scaleAnim.preferFullRefreshRate()
        scaleAnim.fromValue = layer.presentation()?.transform ?? layer.transform
        scaleAnim.toValue = targetTransform
        scaleAnim.duration = 0.16
        scaleAnim.timingFunction = CAMediaTimingFunction(name: .easeIn)
        layer.transform = targetTransform
        layer.add(scaleAnim, forKey: "poofScale")

        let fadeAnim = CABasicAnimation(keyPath: "opacity")
        fadeAnim.preferFullRefreshRate()
        fadeAnim.fromValue = layer.presentation()?.opacity ?? layer.opacity
        fadeAnim.toValue = Float(0.0)
        fadeAnim.duration = 0.16
        fadeAnim.timingFunction = CAMediaTimingFunction(name: .easeIn)
        layer.opacity = 0.0
        layer.add(fadeAnim, forKey: "poofOpacity")

        CATransaction.commit()
    }

    func animateSettleOut(duration: CFTimeInterval) {
        guard let layer else { return }
        let anim = CABasicAnimation(keyPath: "transform")
        anim.preferFullRefreshRate()
        anim.fromValue = layer.presentation()?.transform ?? layer.transform
        anim.toValue = CATransform3DIdentity
        anim.duration = duration
        anim.timingFunction = CAMediaTimingFunction(name: .easeOut)
        layer.transform = CATransform3DIdentity
        layer.add(anim, forKey: "settleScale")

        let fadeAnim = CABasicAnimation(keyPath: "opacity")
        fadeAnim.preferFullRefreshRate()
        fadeAnim.fromValue = layer.presentation()?.opacity ?? layer.opacity
        fadeAnim.toValue = Float(1.0)
        fadeAnim.duration = duration
        layer.opacity = 1.0
        layer.add(fadeAnim, forKey: "settleOpacity")
    }
}

// MARK: - Extension Icon Slot + Top-Right Count Badge + Native macOS Context Menu

private final class FlippedExtensionsHostView: NSView {
    override var isFlipped: Bool { true }
    override var mouseDownCanMoveWindow: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
}

final class ExtensionToolbarIconButton: NSView {
    private(set) var item: BrowserExtensionItem
    var onLeftClick: (() -> Void)?
    var onManage: (() -> Void)?
    var onEdit: (() -> Void)?
    var onRemove: (() -> Void)?
    var onOpenStore: (() -> Void)?
    var onCustomizeToolbar: (() -> Void)?
    var contextMenuProvider: (() -> [BrowserExtensionContextMenuItem])?
    var onTriggerContextMenuItem: ((String) -> Void)?

    private let hoverCircleLayer = CALayer()
    private var hoverTrackingArea: NSTrackingArea?
    private var isHovered = false
    private var isPopupActive = false
    private let iconImageView = NSImageView()
    private let badgeContainer = NSView()
    private let badgeLabel = NSTextField(labelWithString: "")
    private var isDarkMode: Bool
    private var isTrackingLeftClick = false

    override var isFlipped: Bool { true }
    override var mouseDownCanMoveWindow: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }

    override func hitTest(_ point: NSPoint) -> NSView? {
        guard let sup = superview else { return nil }
        let local = convert(point, from: sup)
        return bounds.contains(local) ? self : nil
    }

    init(item: BrowserExtensionItem, isDark: Bool) {
        self.item = item
        self.isDarkMode = isDark
        super.init(frame: .zero)
        setup()
    }

    required init?(coder: NSCoder) { fatalError() }

    private func setup() {
        wantsLayer = true
        layer?.masksToBounds = false
        hoverCircleLayer.cornerRadius = 14.0
        hoverCircleLayer.cornerCurve = .continuous
        hoverCircleLayer.backgroundColor = NSColor.clear.cgColor
        hoverCircleLayer.zPosition = -1
        layer?.addSublayer(hoverCircleLayer)
        toolTip = "\(item.name) (Drag to move)"
        setAccessibilityElement(true)
        setAccessibilityRole(.button)
        setAccessibilityLabel(item.name)
        setAccessibilityIdentifier("extension-\(item.id)")

        iconImageView.translatesAutoresizingMaskIntoConstraints = false
        iconImageView.imageScaling = .scaleProportionallyDown
        iconImageView.wantsLayer = true
        iconImageView.layer?.cornerRadius = 4.0
        iconImageView.layer?.cornerCurve = .continuous
        iconImageView.layer?.masksToBounds = true
        if let icon = item.icon {
            iconImageView.image = icon
            iconImageView.contentTintColor = nil
        } else {
            iconImageView.image = AssetLoader.shared.symbol(named: "puzzlepiece.extension.fill", pointSize: 15.0, weight: .regular)
            iconImageView.contentTintColor = isDarkMode ? .white : NSColor(white: 0.16, alpha: 1.0)
        }
        addSubview(iconImageView)

        badgeContainer.translatesAutoresizingMaskIntoConstraints = false
        badgeContainer.wantsLayer = true
        badgeContainer.layer?.cornerRadius = 7.5
        badgeContainer.layer?.cornerCurve = .continuous
        badgeContainer.layer?.masksToBounds = true
        badgeContainer.layer?.zPosition = 20

        badgeLabel.translatesAutoresizingMaskIntoConstraints = false
        badgeLabel.font = NSFont.monospacedDigitSystemFont(ofSize: 9.5, weight: .bold)
        badgeLabel.textColor = .white
        badgeLabel.alignment = .center
        badgeContainer.addSubview(badgeLabel)
        addSubview(badgeContainer)

        NSLayoutConstraint.activate([
            iconImageView.centerXAnchor.constraint(equalTo: centerXAnchor),
            iconImageView.centerYAnchor.constraint(equalTo: centerYAnchor),
            iconImageView.widthAnchor.constraint(equalToConstant: 18),
            iconImageView.heightAnchor.constraint(equalToConstant: 18),

            // Match Safari Tahoe's exact top-right red notification dot perched on the icon shoulder
            badgeContainer.centerXAnchor.constraint(equalTo: iconImageView.trailingAnchor, constant: 1.5),
            badgeContainer.centerYAnchor.constraint(equalTo: iconImageView.topAnchor, constant: -1.5),
            badgeContainer.heightAnchor.constraint(equalToConstant: 15),
            badgeContainer.widthAnchor.constraint(greaterThanOrEqualToConstant: 15),

            badgeLabel.leadingAnchor.constraint(equalTo: badgeContainer.leadingAnchor, constant: 3.5),
            badgeLabel.trailingAnchor.constraint(equalTo: badgeContainer.trailingAnchor, constant: -3.5),
            badgeLabel.centerYAnchor.constraint(equalTo: badgeContainer.centerYAnchor)
        ])

        if let text = item.badgeText, !text.isEmpty {
            badgeLabel.stringValue = text
            // Native macOS Safari always renders extension notification badges in Safari notification red (#EE3E38)
            badgeContainer.layer?.backgroundColor = NSColor(srgbRed: 0.933, green: 0.243, blue: 0.220, alpha: 1.0).cgColor
            badgeContainer.isHidden = false
        } else {
            badgeContainer.isHidden = true
        }
    }

    /// Updates icon, badge, and accessibility metadata in place without tearing down the view or triggering animations.
    func update(item newItem: BrowserExtensionItem) {
        let prev = self.item
        self.item = newItem

        if newItem.name != prev.name {
            toolTip = "\(newItem.name) (Drag to move)"
            setAccessibilityLabel(newItem.name)
        }

        if newItem.icon !== prev.icon {
            if let icon = newItem.icon {
                iconImageView.image = icon
                iconImageView.contentTintColor = nil
            } else {
                iconImageView.image = AssetLoader.shared.symbol(named: "puzzlepiece.extension.fill", pointSize: 15.0, weight: .regular)
                iconImageView.contentTintColor = isDarkMode ? .white : NSColor(white: 0.16, alpha: 1.0)
            }
        }

        let newText = (newItem.badgeText?.isEmpty == false) ? newItem.badgeText : nil
        let oldText = (prev.badgeText?.isEmpty == false) ? prev.badgeText : nil
        if newText != oldText {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            if let text = newText {
                badgeLabel.stringValue = text
                badgeContainer.layer?.backgroundColor = (newItem.badgeColor ?? NSColor(srgbRed: 0.933, green: 0.243, blue: 0.220, alpha: 1.0)).cgColor
                badgeContainer.isHidden = false
            } else {
                badgeLabel.stringValue = ""
                badgeContainer.isHidden = true
            }
            CATransaction.commit()
        }
    }

    override func layout() {
        super.layout()
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        let d: CGFloat = min(28.0, min(bounds.width, bounds.height) - 4.0)
        hoverCircleLayer.frame = CGRect(
            x: ((bounds.width - d) / 2.0).rounded(),
            y: ((bounds.height - d) / 2.0).rounded(),
            width: d,
            height: d
        )
        hoverCircleLayer.cornerRadius = d / 2.0
        CATransaction.commit()
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let hoverTrackingArea { removeTrackingArea(hoverTrackingArea) }
        let area = NSTrackingArea(
            rect: bounds,
            options: [.mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(area)
        hoverTrackingArea = area
    }

    private var currentHoverColor: CGColor {
        let alpha: CGFloat = isPopupActive
            ? (isDarkMode ? 0.18 : 0.10)
            : (isDarkMode ? 0.12 : 0.06)
        return (isDarkMode
            ? NSColor.white.withAlphaComponent(alpha)
            : NSColor.black.withAlphaComponent(alpha)).cgColor
    }

    private func syncHighlightLayer() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        hoverCircleLayer.backgroundColor = (isHovered || isPopupActive) ? currentHoverColor : NSColor.clear.cgColor
        CATransaction.commit()
    }

    func setPopupActive(_ active: Bool) {
        guard isPopupActive != active else { return }
        isPopupActive = active
        toolTip = active ? nil : "\(item.name) (Drag to move)"
        syncHighlightLayer()
    }

    override func mouseEntered(with event: NSEvent) {
        isHovered = true
        syncHighlightLayer()
    }

    override func mouseExited(with event: NSEvent) {
        isHovered = false
        syncHighlightLayer()
    }

    func applyDarkMode(_ dark: Bool) {
        self.isDarkMode = dark
        syncHighlightLayer()
        if item.icon == nil {
            iconImageView.contentTintColor = dark ? .white : NSColor(white: 0.16, alpha: 1.0)
        }
    }

    override func mouseDown(with event: NSEvent) {
        isTrackingLeftClick = true
    }

    override func mouseUp(with event: NSEvent) {
        let shouldFireClick = isTrackingLeftClick
        isTrackingLeftClick = false
        if shouldFireClick && bounds.contains(convert(event.locationInWindow, from: nil)) {
            onLeftClick?()
        }
    }

    // Native macOS right-click context menu matching Safari:
    //   <Extension Name> >  (live chrome.contextMenus hierarchy)
    //   ---
    //   Manage Extension…
    //   ---
    //   Customize Toolbar…
    override func menu(for event: NSEvent) -> NSMenu? {
        let menu = NSMenu(title: item.name)
        menu.autoenablesItems = false

        let extSub = NSMenu(title: item.name)
        extSub.autoenablesItems = false

        let liveItems = contextMenuProvider?() ?? []
        if !liveItems.isEmpty {
            populateSubmenu(extSub, with: liveItems)
        } else {
            let openItem = NSMenuItem(title: "Open \(item.name)", action: #selector(ctxOpenPopup), keyEquivalent: "")
            openItem.target = self
            extSub.addItem(openItem)
            extSub.addItem(.separator())
            let versionItem = NSMenuItem(title: "Version \(item.version.isEmpty ? "1.0" : item.version)", action: nil, keyEquivalent: "")
            versionItem.isEnabled = false
            extSub.addItem(versionItem)
        }

        let nameItem = NSMenuItem(title: item.name, action: nil, keyEquivalent: "")
        nameItem.submenu = extSub
        menu.addItem(nameItem)

        menu.addItem(.separator())

        if onEdit != nil, DescribedExtensionDraft.read(at: item.installPath) != nil {
            let edit = NSMenuItem(title: "Edit Extension…", action: #selector(ctxEdit), keyEquivalent: "")
            edit.target = self
            menu.addItem(edit)
        }

        let manageItem = NSMenuItem(title: "Manage Extension…", action: #selector(ctxManage), keyEquivalent: "")
        manageItem.target = self
        menu.addItem(manageItem)

        menu.addItem(.separator())

        let customizeItem = NSMenuItem(title: "Customize Toolbar…", action: #selector(ctxCustomizeToolbar), keyEquivalent: "")
        customizeItem.target = self
        menu.addItem(customizeItem)

        return menu
    }

    private func populateSubmenu(_ menu: NSMenu, with nodes: [BrowserExtensionContextMenuItem]) {
        for node in nodes {
            if node.isSeparator {
                if !menu.items.isEmpty && !(menu.items.last?.isSeparatorItem ?? false) {
                    menu.addItem(.separator())
                }
                continue
            }
            if !node.children.isEmpty {
                let sub = NSMenu(title: node.title)
                sub.autoenablesItems = false
                populateSubmenu(sub, with: node.children)
                let parentMenuItem = NSMenuItem(title: node.title, action: nil, keyEquivalent: "")
                parentMenuItem.isEnabled = node.isEnabled
                parentMenuItem.submenu = sub
                menu.addItem(parentMenuItem)
            } else {
                let leaf = NSMenuItem(title: node.title, action: #selector(ctxExtensionMenuItemClicked(_:)), keyEquivalent: "")
                leaf.target = self
                leaf.representedObject = node.id
                leaf.isEnabled = node.isEnabled
                leaf.state = node.isChecked ? .on : .off
                menu.addItem(leaf)
            }
        }
        while let last = menu.items.last, last.isSeparatorItem {
            menu.removeItem(last)
        }
    }

    func setCustomizeWiggle(_ active: Bool, phase: Double = 0.0) {
        wantsLayer = true
        guard let layer else { return }
        layer.removeAnimation(forKey: "sxCustomizeWiggleX")
        guard active else { return }

        let anim = CAKeyframeAnimation(keyPath: "transform.translation.x")
        anim.values = [0.0, -1.7, 1.7, 0.0]
        anim.keyTimes = [0.0, 0.25, 0.75, 1.0]
        anim.timingFunctions = [
            CAMediaTimingFunction(name: .easeOut),
            CAMediaTimingFunction(name: .easeInEaseOut),
            CAMediaTimingFunction(name: .easeIn)
        ]
        anim.duration = 0.72
        anim.timeOffset = phase
        anim.repeatCount = .infinity
        layer.add(anim, forKey: "sxCustomizeWiggleX")
    }

    @objc private func ctxOpenPopup() { onLeftClick?() }
    @objc private func ctxManage() { onManage?() }
    @objc private func ctxEdit() { onEdit?() }
    @objc private func ctxRemove() { onRemove?() }
    @objc private func ctxOpenStore() { onOpenStore?() }
    @objc private func ctxCustomizeToolbar() { onCustomizeToolbar?() }

    @objc private func ctxExtensionMenuItemClicked(_ sender: NSMenuItem) {
        guard let menuItemID = sender.representedObject as? String, !menuItemID.isEmpty else { return }
        onTriggerContextMenuItem?(menuItemID)
    }
}
