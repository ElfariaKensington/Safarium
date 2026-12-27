import AppKit

enum StartPageSection: String, CaseIterable {
    case favorites, recentlyViewed, suggestions, privacyReport, readingList, recentlyClosed

    var label: (title: String, symbol: String) {
        switch self {
        case .favorites: return ("Favorites", "star")
        case .recentlyViewed: return ("Recently Viewed", "rectangle.stack")
        case .suggestions: return ("Suggestions", "globe")
        case .privacyReport: return ("Privacy Report", "shield.lefthalf.filled")
        case .readingList: return ("Reading List", "eyeglasses")
        case .recentlyClosed: return ("Recently Closed Tabs", "square.on.square")
        }
    }

    // Preserve the order of known sections and append newly introduced ones.
    static func order(from stored: [String]) -> [Self] {
        var seen = Set<Self>()
        return (stored.compactMap(Self.init(rawValue:)) + allCases).filter { seen.insert($0).inserted }
    }

    static func frequentSites(in history: [AssetLoader.HistoryEntry]) -> [(String, URL)] {
        var sites: [String: (visits: Int, date: Date, url: URL)] = [:]
        for entry in history where entry.visitCount > 0 {
            guard let url = URL(string: entry.url), url.isWebURL, let host = url.host?.lowercased(), !host.isEmpty else { continue }
            let domain = host.hasPrefix("www.") ? String(host.dropFirst(4)) : host
            var site = sites[domain] ?? (0, entry.lastVisited, url)
            site.visits += min(Int.max - site.visits, entry.visitCount)
            if site.date < entry.lastVisited { site.date = entry.lastVisited; site.url = url }
            sites[domain] = site
        }
        return sites.filter { $0.value.visits > 1 }.sorted {
            if $0.value.visits != $1.value.visits { return $0.value.visits > $1.value.visits }
            if $0.value.date != $1.value.date { return $0.value.date > $1.value.date }
            return $0.key < $1.key
        }.prefix(6).map { ($0.key, $0.value.url) }
    }
}

/// The checkbox remains a native keyboard control. Dragging the icon or title moves
/// the whole row, with the fixed options below kept outside the drop area.
final class StartPageSectionRows: NSView {
    static let pitch: CGFloat = 26
    override var isFlipped: Bool { true }
    override var mouseDownCanMoveWindow: Bool { false }
    override var acceptsFirstResponder: Bool { true }
    var onChange: (([StartPageSection]) -> Void)?
    private var rows: [(section: StartPageSection, view: NSView, check: NSButton)] = []
    private var source: Int?
    private var destination: Int?
    private var down = NSPoint.zero
    private var grabY: CGFloat = 0

    func add(_ section: StartPageSection, row: NSView, check: NSButton) {
        row.wantsLayer = true
        row.layer?.cornerRadius = 7
        row.frame.origin.y = CGFloat(rows.count) * Self.pitch
        rows.append((section, row, check))
        addSubview(row)
    }

    override func hitTest(_ point: NSPoint) -> NSView? {
        guard let hit = super.hitTest(point) else { return nil }
        return hit is NSButton ? hit : self
    }

    override func mouseDown(with event: NSEvent) {
        cancelOperation(nil)
        window?.makeFirstResponder(self)
        down = convert(event.locationInWindow, from: nil)
        guard let index = rows.firstIndex(where: { $0.view.frame.contains(down) }) else { return }
        source = index
        let row = rows[index].view
        grabY = down.y - (row.layer?.presentation()?.frame.minY ?? row.frame.minY)
        row.layer?.backgroundColor = NSColor.labelColor.withAlphaComponent(0.08).cgColor
    }

    override func mouseDragged(with event: NSEvent) {
        guard let source else { return }
        let p = convert(event.locationInWindow, from: nil)
        guard destination != nil || hypot(p.x - down.x, p.y - down.y) >= 5 else { return }
        let row = rows[source].view
        if destination == nil {
            row.layer?.removeAnimation(forKey: "position")
            row.layer?.zPosition = 1
        }
        let y = max(0, min(bounds.height - Self.pitch, p.y - grabY))
        row.setFrameOrigin(NSPoint(x: 0, y: y))
        let slot = Int((y / Self.pitch).rounded())
        if slot != destination {
            destination = slot
            var preview = rows
            preview.insert(preview.remove(at: source), at: slot)
            position(preview.map(\.view), except: row)
        }
    }

    private func position(_ views: [NSView], except held: NSView? = nil) {
        NSAnimationContext.runAnimationGroup { context in
            context.duration = MotionPreference.reduced ? 0 : 0.22
            context.timingFunction = CAMediaTimingFunction(controlPoints: 0.22, 1, 0.36, 1)
            for (i, view) in views.enumerated() where view !== held {
                view.animator().setFrameOrigin(NSPoint(x: 0, y: CGFloat(i) * Self.pitch))
            }
        }
    }

    override func mouseUp(with event: NSEvent) {
        guard let source else { return }
        let p = convert(event.locationInWindow, from: nil)
        let row = rows[source]
        let click = destination == nil && row.view.frame.contains(p)
        let move = bounds.contains(p) && destination != nil && destination != source
        if move, let destination { rows.insert(rows.remove(at: source), at: destination) }
        finish(row.view)
        if move { onChange?(rows.map(\.section)) }
        if click { row.check.performClick(nil) }
    }

    private func finish(_ view: NSView) {
        view.layer?.backgroundColor = nil
        view.layer?.zPosition = 0
        if destination != nil { position(rows.map(\.view)) }
        source = nil
        destination = nil
    }

    override func cancelOperation(_ sender: Any?) {
        if let source { finish(rows[source].view) }
    }

    @objc private func lostFocus() { cancelOperation(nil) }

    override func viewWillMove(toWindow newWindow: NSWindow?) {
        cancelOperation(nil)
        NotificationCenter.default.removeObserver(self, name: NSWindow.didResignKeyNotification, object: window)
        if let newWindow {
            NotificationCenter.default.addObserver(self, selector: #selector(lostFocus),
                                                   name: NSWindow.didResignKeyNotification, object: newWindow)
        }
        super.viewWillMove(toWindow: newWindow)
    }
}
