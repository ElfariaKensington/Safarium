import AppKit

/// Safari's Favorites Bar (View > Show Favorites Bar, ⇧⌘B): one row of favorites under the toolbar, on the toolbar's
/// glass. Items that don't fit go into a trailing » menu.
final class FavoritesBarView: NSView {
    static let barHeight: CGFloat = 28.0
    private static let itemHeight: CGFloat = 22.0
    private static let horizontalInset: CGFloat = 10.0
    private static let itemSpacing: CGFloat = 2.0
    private static let maxItemWidth: CGFloat = 180.0

    /// (url, openInNewTab)
    var onOpenURL: ((URL, Bool) -> Void)?

    private var entries: [AssetLoader.BookmarkEntry] = []
    private var itemButtons: [FavoritesBarItemButton] = []
    private let overflowButton = NSButton()
    private var overflowStart = Int.max
    private var prefersLightInk = false

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        overflowButton.isBordered = false
        overflowButton.title = ""
        overflowButton.image = NSImage(systemSymbolName: "chevron.right.2", accessibilityDescription: "More Favorites")
        overflowButton.imageScaling = .scaleProportionallyDown
        overflowButton.target = self
        overflowButton.action = #selector(showOverflowMenu(_:))
        overflowButton.isHidden = true
        addSubview(overflowButton)
        NotificationCenter.default.addObserver(self, selector: #selector(favoritesDidChange),
                                               name: .safariumFavoritesDidChange, object: nil)
        reload()
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) has not been implemented") }

    deinit { NotificationCenter.default.removeObserver(self) }

    override var isFlipped: Bool { true }

    func apply(theme: AdaptiveChromeTheme) {
        guard theme.prefersLightInk != prefersLightInk else { return }
        prefersLightInk = theme.prefersLightInk
        for button in itemButtons { button.prefersLightInk = prefersLightInk }
        overflowButton.contentTintColor = inkColor
    }

    private var inkColor: NSColor { prefersLightInk ? NSColor(white: 1, alpha: 0.88) : NSColor(white: 0, alpha: 0.78) }

    @objc private func favoritesDidChange() { reload() }

    func reload() {
        entries = AssetLoader.shared.favorites()
        itemButtons.forEach { $0.removeFromSuperview() }
        itemButtons = entries.enumerated().map { idx, entry in
            let button = FavoritesBarItemButton(entry: entry)
            button.prefersLightInk = prefersLightInk
            button.tag = idx
            button.target = self
            button.action = #selector(itemClicked(_:))
            addSubview(button)
            return button
        }
        overflowButton.contentTintColor = inkColor
        needsLayout = true
    }

    override func layout() {
        super.layout()
        let overflowW: CGFloat = 22
        let y = ((bounds.height - Self.itemHeight) / 2).rounded()
        var x = Self.horizontalInset
        let limit = bounds.width - Self.horizontalInset
        overflowStart = Int.max
        for (idx, button) in itemButtons.enumerated() {
            let w = min(Self.maxItemWidth, ceil(button.intrinsicContentSize.width))
            let reserve = idx == itemButtons.count - 1 ? 0 : overflowW + Self.itemSpacing
            if overflowStart == Int.max, x + w > limit - reserve {
                overflowStart = idx
            }
            button.isHidden = idx >= overflowStart
            if !button.isHidden {
                button.frame = NSRect(x: x, y: y, width: w, height: Self.itemHeight)
                x += w + Self.itemSpacing
            }
        }
        overflowButton.isHidden = overflowStart == Int.max
        overflowButton.frame = NSRect(x: limit - overflowW, y: y, width: overflowW, height: Self.itemHeight)
    }

    @objc private func itemClicked(_ sender: NSButton) {
        guard entries.indices.contains(sender.tag), let url = URL(string: entries[sender.tag].url) else { return }
        let newTab = NSApp.currentEvent?.modifierFlags.contains(.command) ?? false
        onOpenURL?(url, newTab)
    }

    @objc private func showOverflowMenu(_ sender: NSButton) {
        guard overflowStart < entries.count else { return }
        let menu = NSMenu()
        for idx in overflowStart..<entries.count {
            let entry = entries[idx]
            let item = NSMenuItem(title: entry.title.isEmpty ? entry.url : entry.title, action: #selector(itemClicked(_:)), keyEquivalent: "")
            item.target = self
            item.tag = idx
            let icon = FaviconCache.shared.cachedImage(forURLString: entry.url)?.copy() as? NSImage
            icon?.size = NSSize(width: 16, height: 16)
            item.image = icon
            menu.addItem(item)
        }
        menu.popUp(positioning: nil, at: NSPoint(x: 0, y: sender.bounds.maxY + 4), in: sender)
    }
}

private final class FavoritesBarItemButton: NSButton {
    var prefersLightInk = false { didSet { updateAppearance() } }
    private var isHovered = false { didSet { updateAppearance() } }
    private var tracking: NSTrackingArea?

    init(entry: AssetLoader.BookmarkEntry) {
        super.init(frame: .zero)
        isBordered = false
        wantsLayer = true
        layer?.cornerRadius = 6
        imagePosition = .imageLeading
        imageHugsTitle = true
        lineBreakMode = .byTruncatingTail
        font = NSFont.systemFont(ofSize: 12)
        title = entry.title.isEmpty ? (URL(string: entry.url)?.host ?? entry.url) : entry.title
        toolTip = entry.url
        if let icon = FaviconCache.shared.cachedImage(forURLString: entry.url)?.copy() as? NSImage {
            icon.size = NSSize(width: 14, height: 14)
            image = icon
        }
        updateAppearance()
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) has not been implemented") }

    override var intrinsicContentSize: NSSize {
        var size = super.intrinsicContentSize
        size.width += 14
        return size
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let tracking { removeTrackingArea(tracking) }
        let area = NSTrackingArea(rect: bounds, options: [.mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect], owner: self)
        addTrackingArea(area)
        tracking = area
    }

    override func mouseEntered(with event: NSEvent) { isHovered = true }
    override func mouseExited(with event: NSEvent) { isHovered = false }

    private func updateAppearance() {
        let ink = prefersLightInk ? NSColor(white: 1, alpha: 0.9) : NSColor(white: 0, alpha: 0.82)
        attributedTitle = NSAttributedString(string: title, attributes: [
            .foregroundColor: ink,
            .font: NSFont.systemFont(ofSize: 12)
        ])
        let hover = prefersLightInk ? NSColor(white: 1, alpha: 0.14) : NSColor(white: 0, alpha: 0.07)
        layer?.backgroundColor = isHovered ? hover.cgColor : nil
    }
}
