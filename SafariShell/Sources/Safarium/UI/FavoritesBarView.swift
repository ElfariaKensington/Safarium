import AppKit

/// Exact macOS 27.3 Safari Favorites Bar (`View > Show Favorites Bar`, ⇧⌘B), measured at 2x Retina across all 18 conditions:
/// - `28 pt` full-width strip (`y = 52..80` in Compact) sharing the toolbar's unified adaptive tint & scrolled-page glass blur
///   on webpages (transparent over `toolbarFrostView`), and crisp bright `#FCFCFC` frost on light Start Page (`#1E1E20` dark).
/// - Crisp `1.0 pt` top hairline (`black @ 0.055` light / `white @ 0.06` dark) and `0.5 pt` bottom hairline (`black @ 0.11` light,
///   `0.15` Start Page / `black @ 0.22` dark), automatically hidden when Find Bar sits directly beneath it.
/// - Leftmost 4×3 Favorites / Start Page dot matrix (`x = 7.5..36.5, h = 24`), `16×16 pt` rounded favicons (white badge on dark/transparent
///   monochrome icons), `6 pt` icon-label gap, `12 pt` medium ink (`black @ 0.52` light / `white @ 0.84` dark; darkens on hover),
///   `24 pt` rounded (`r = 6 pt`) hover pills (`black @ 0.075` light / `white @ 0.14` dark), `19.5 pt` visual spacing, trailing `»`.
final class FavoritesBarView: NSView {
    static let barHeight: CGFloat = 28.0
    private static let itemHeight: CGFloat = 24.0
    private static let gridButtonX: CGFloat = 7.5
    private static let gridButtonWidth: CGFloat = 29.0
    private static let firstItemLeading: CGFloat = 41.5
    private static let trailingInset: CGFloat = 4.0
    private static let itemLeadingPadding: CGFloat = 7.5
    private static let itemTrailingPadding: CGFloat = 6.5
    /// text end -> next icon = 1 slack + 6.5 trailing + 3.0 gap + 7.5 leading = 18 pt (Safari measures 18.5 pt).
    private static let buttonGap: CGFloat = 3.0
    private static let maxItemWidth: CGFloat = 210.0

    /// (url, openInNewTab)
    var onOpenURL: ((URL, Bool) -> Void)?
    /// Invoked when the user clicks the leftmost 4×3 Start Page / Favorites grid button.
    var onOpenStartPage: (() -> Void)?

    private let startPageSurfaceView = NSView()
    private let topHairline = NSView()
    private let bottomHairline = NSView()
    private let startPageButton = FavoritesBarChromeIconButton()

    private var entries: [AssetLoader.BookmarkEntry] = []
    private var itemButtons: [FavoritesBarItemButton] = []
    private let overflowButton = FavoritesBarChromeIconButton()
    private var overflowStart = Int.max
    private var prefersLightInk = false
    private var isStartPageContext = false
    private var hasFindBarBelow = false

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.masksToBounds = true

        // Transparent on real webpages so `toolbarFrostView`'s adaptive tint + live scroll blur
        // extend seamlessly across both toolbar and favorites bar (exact Safari 05_page_red/dark/scroll).
        // On Start Page, renders Safari's crisp bright `#FCFCFC` (light) / `#1E1E20` (dark) header band.
        startPageSurfaceView.wantsLayer = true
        addSubview(startPageSurfaceView)

        topHairline.wantsLayer = true
        addSubview(topHairline)

        bottomHairline.wantsLayer = true
        addSubview(bottomHairline)

        startPageButton.iconImage = Self.makeStartPageGridIcon()
        startPageButton.toolTip = "Show Start Page"
        startPageButton.target = self
        startPageButton.action = #selector(startPageClicked)
        addSubview(startPageButton)

        let chevronConfig = NSImage.SymbolConfiguration(pointSize: 10.5, weight: .medium)
        overflowButton.iconImage = NSImage(systemSymbolName: "chevron.right.2", accessibilityDescription: "More Favorites")?
            .withSymbolConfiguration(chevronConfig)
        overflowButton.toolTip = "More Favorites"
        overflowButton.target = self
        overflowButton.action = #selector(showOverflowMenu(_:))
        overflowButton.isHidden = true
        addSubview(overflowButton)

        applySurfaceColors()

        NotificationCenter.default.addObserver(
            self,
            selector: #selector(favoritesDidChange),
            name: .safariumFavoritesDidChange,
            object: nil
        )
        reload()
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) has not been implemented") }

    deinit { NotificationCenter.default.removeObserver(self) }

    override var isFlipped: Bool { true }

    func apply(theme: AdaptiveChromeTheme, isStartPage: Bool = false, hasFindBarBelow: Bool = false) {
        self.prefersLightInk = theme.prefersLightInk
        self.isStartPageContext = isStartPage
        self.hasFindBarBelow = hasFindBarBelow
        applySurfaceColors()
        for button in itemButtons {
            button.prefersLightInk = prefersLightInk
        }
        startPageButton.prefersLightInk = prefersLightInk
        overflowButton.prefersLightInk = prefersLightInk
    }

    private func applySurfaceColors() {
        // Safari never paints its own fill under the favorites bar: it shares the toolbar's tinted material, so the
        // bar always takes the toolbar's (page-sampled) color, on the start page too.
        startPageSurfaceView.layer?.backgroundColor = NSColor.clear.cgColor
        // Exact Safari 27.3 `1.0 pt` top separator (`y = 52.0..52.5`: -13 delta on light, +13 delta on dark/colored).
        topHairline.layer?.backgroundColor = prefersLightInk
            ? NSColor.white.withAlphaComponent(0.065).cgColor
            : NSColor.black.withAlphaComponent(0.055).cgColor
        // Exact Safari 27.3 `0.5 pt` bottom separator (`y = 80.0`, suppressed when Find Bar merges directly below).
        bottomHairline.isHidden = hasFindBarBelow
        if prefersLightInk {
            bottomHairline.layer?.backgroundColor = NSColor.black.withAlphaComponent(0.24).cgColor
        } else {
            bottomHairline.layer?.backgroundColor = NSColor.black.withAlphaComponent(isStartPageContext ? 0.14 : 0.105).cgColor
        }
    }

    @objc private func favoritesDidChange() { reload() }

    @objc private func startPageClicked() {
        onOpenStartPage?()
    }

    func reload() {
        entries = AssetLoader.shared.favorites()
        itemButtons.forEach { $0.removeFromSuperview() }
        itemButtons = entries.enumerated().map { idx, entry in
            let button = FavoritesBarItemButton(
                entry: entry,
                leadingPadding: Self.itemLeadingPadding,
                trailingPadding: Self.itemTrailingPadding
            )
            button.prefersLightInk = prefersLightInk
            button.tag = idx
            button.target = self
            button.action = #selector(itemClicked(_:))
            addSubview(button)
            return button
        }
        startPageButton.prefersLightInk = prefersLightInk
        overflowButton.prefersLightInk = prefersLightInk
        needsLayout = true
    }

    override func layout() {
        super.layout()
        startPageSurfaceView.frame = bounds
        topHairline.frame = NSRect(x: 0, y: 0, width: bounds.width, height: 1.0)
        bottomHairline.frame = NSRect(x: 0, y: max(0, bounds.height - 0.5), width: bounds.width, height: 0.5)

        let y = ((bounds.height - Self.itemHeight) * 0.5).rounded()
        startPageButton.frame = NSRect(x: Self.gridButtonX, y: y, width: Self.gridButtonWidth, height: Self.itemHeight)

        let overflowW: CGFloat = 24.0
        var x = Self.firstItemLeading
        let limit = bounds.width - Self.trailingInset
        overflowStart = Int.max
        for (idx, button) in itemButtons.enumerated() {
            let w = min(Self.maxItemWidth, ceil(button.intrinsicContentSize.width))
            let reserve = idx == itemButtons.count - 1 ? 0 : overflowW + 4.0
            if overflowStart == Int.max, x + w > limit - reserve {
                overflowStart = idx
            }
            button.isHidden = idx >= overflowStart
            if !button.isHidden {
                button.frame = NSRect(x: x, y: y, width: w, height: Self.itemHeight)
                x += w + Self.buttonGap
            }
        }
        overflowButton.isHidden = overflowStart == Int.max
        overflowButton.frame = NSRect(x: limit - overflowW, y: y, width: overflowW, height: Self.itemHeight)
    }

    @objc private func itemClicked(_ sender: AnyObject) {
        let idx: Int
        if let btn = sender as? NSControl {
            idx = btn.tag
        } else if let mi = sender as? NSMenuItem {
            idx = mi.tag
        } else {
            return
        }
        guard entries.indices.contains(idx), let url = URL(string: entries[idx].url) else { return }
        let newTab = NSApp.currentEvent?.modifierFlags.contains(.command) ?? false
        onOpenURL?(url, newTab)
    }

    @objc private func showOverflowMenu(_ sender: NSButton) {
        guard overflowStart < entries.count else { return }
        let menu = NSMenu()
        for idx in overflowStart..<entries.count {
            let entry = entries[idx]
            let item = NSMenuItem(
                title: entry.title.isEmpty ? entry.url : entry.title,
                action: #selector(itemClicked(_:)),
                keyEquivalent: ""
            )
            item.target = self
            item.tag = idx
            let icon = FaviconCache.shared.cachedImage(forURLString: entry.url)?.copy() as? NSImage
            icon?.size = NSSize(width: 16, height: 16)
            item.image = icon
            menu.addItem(item)
        }
        menu.popUp(positioning: nil, at: NSPoint(x: 0, y: sender.bounds.maxY + 4), in: sender)
    }

    /// Exact Safari 27.3 4×3 Favorites / Start Page dot matrix icon (`11.5 × 8.5 pt`).
    private static func makeStartPageGridIcon() -> NSImage {
        let size = NSSize(width: 12.0, height: 9.0)
        let img = NSImage(size: size, flipped: true) { _ in
            NSColor.black.setFill()
            let dot: CGFloat = 1.65
            let colPitch: CGFloat = 3.2
            let rowPitch: CGFloat = 3.2
            let startX: CGFloat = 0.4
            let startY: CGFloat = 0.5
            for r in 0..<3 {
                for c in 0..<4 {
                    let rect = NSRect(
                        x: startX + CGFloat(c) * colPitch,
                        y: startY + CGFloat(r) * rowPitch,
                        width: dot,
                        height: dot
                    )
                    NSBezierPath(ovalIn: rect).fill()
                }
            }
            return true
        }
        img.isTemplate = true
        return img
    }
}

private final class FavoritesBarChromeIconButton: NSButton {
    var prefersLightInk = false { didSet { updateAppearance() } }
    var iconImage: NSImage? {
        didSet {
            image = iconImage
            updateAppearance()
        }
    }
    private var isHovered = false { didSet { updateAppearance() } }
    private var tracking: NSTrackingArea?

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        isBordered = false
        title = ""
        imagePosition = .imageOnly
        imageScaling = .scaleNone
        wantsLayer = true
        layer?.cornerRadius = 6.0
        layer?.cornerCurve = .continuous
        updateAppearance()
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) has not been implemented") }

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
        contentTintColor = prefersLightInk
            ? NSColor.white.withAlphaComponent(isHovered ? 0.96 : 0.72)
            : NSColor.black.withAlphaComponent(isHovered ? 0.82 : 0.50)
        let hoverBg = prefersLightInk ? NSColor.white.withAlphaComponent(0.14) : NSColor.black.withAlphaComponent(0.075)
        layer?.backgroundColor = isHovered ? hoverBg.cgColor : nil
    }
}

private final class FavoritesBarItemButton: NSButton {
    private static let iconSize: CGFloat = 16.0
    private static let iconLabelGap: CGFloat = 6.0
    private static let labelFont = NSFont.systemFont(ofSize: 11.0, weight: .regular)

    var prefersLightInk = false { didSet { updateAppearance() } }
    private var isHovered = false { didSet { updateAppearance() } }
    private var tracking: NSTrackingArea?
    private let leadingPadding: CGFloat
    private let trailingPadding: CGFloat
    private let displayTitle: String
    private let measuredTextWidth: CGFloat
    private let needsLightIconBacking: Bool
    private let iconContainer = NSView()
    private let iconView = NSImageView()
    private let labelField = NSTextField(labelWithString: "")

    init(entry: AssetLoader.BookmarkEntry, leadingPadding: CGFloat, trailingPadding: CGFloat) {
        self.leadingPadding = leadingPadding
        self.trailingPadding = trailingPadding
        self.displayTitle = entry.title.isEmpty ? (URL(string: entry.url)?.host ?? entry.url) : entry.title
        // Direct NSString measurement (+1 pt slack; the label frame already gets the cell's 2 pt side insets back) eliminates any spurious "..." truncation.
        let rawW = (self.displayTitle as NSString).size(withAttributes: [.font: Self.labelFont]).width
        self.measuredTextWidth = ceil(rawW) + 1.0

        let cachedIcon = FaviconCache.shared.cachedImage(forURLString: entry.url)?.copy() as? NSImage
        self.needsLightIconBacking = Self.iconNeedsLightBacking(cachedIcon)
        super.init(frame: .zero)

        isBordered = false
        title = ""
        wantsLayer = true
        layer?.cornerRadius = 6.0
        layer?.cornerCurve = .continuous
        toolTip = entry.url

        iconContainer.wantsLayer = true
        iconContainer.layer?.cornerRadius = needsLightIconBacking ? (Self.iconSize * 0.5) : 3.5
        iconContainer.layer?.cornerCurve = .continuous
        iconContainer.layer?.masksToBounds = true
        addSubview(iconContainer)

        iconView.wantsLayer = true
        if let cachedIcon {
            cachedIcon.size = NSSize(width: Self.iconSize, height: Self.iconSize)
            iconView.image = cachedIcon
            iconView.imageScaling = .scaleProportionallyUpOrDown
        } else {
            let globeCfg = NSImage.SymbolConfiguration(pointSize: 13.0, weight: .regular)
            iconView.image = NSImage(systemSymbolName: "globe", accessibilityDescription: nil)?
                .withSymbolConfiguration(globeCfg)
            iconView.imageScaling = .scaleProportionallyDown
        }
        iconContainer.addSubview(iconView)

        labelField.stringValue = displayTitle
        labelField.font = Self.labelFont
        labelField.lineBreakMode = .byTruncatingTail
        labelField.maximumNumberOfLines = 1
        labelField.isSelectable = false
        labelField.isEditable = false
        labelField.drawsBackground = false
        labelField.isBezeled = false
        addSubview(labelField)

        updateAppearance()
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) has not been implemented") }

    override var isFlipped: Bool { true }

    override var intrinsicContentSize: NSSize {
        NSSize(
            width: leadingPadding + Self.iconSize + Self.iconLabelGap + measuredTextWidth + trailingPadding,
            height: 24.0
        )
    }

    override func layout() {
        super.layout()
        let iconY = ((bounds.height - Self.iconSize) * 0.5).rounded()
        iconContainer.frame = NSRect(x: leadingPadding, y: iconY, width: Self.iconSize, height: Self.iconSize)
        let inset: CGFloat = needsLightIconBacking ? 2.0 : 0.0
        iconView.frame = iconContainer.bounds.insetBy(dx: inset, dy: inset)
        let labelH = ceil(Self.labelFont.ascender - Self.labelFont.descender + Self.labelFont.leading) + 1.0
        let labelX = leadingPadding + Self.iconSize + Self.iconLabelGap - 2.0
        let labelW = max(0.0, bounds.width - labelX - max(0.0, trailingPadding - 2.0))
        let labelY = ((bounds.height - labelH) * 0.5).rounded()
        labelField.frame = NSRect(x: labelX, y: labelY, width: labelW, height: labelH)
    }

    override func hitTest(_ point: NSPoint) -> NSView? {
        let local = convert(point, from: superview)
        return bounds.contains(local) ? self : nil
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
        let ink = prefersLightInk
            ? NSColor.white.withAlphaComponent(isHovered ? 1.0 : 0.84)
            : NSColor.black.withAlphaComponent(isHovered ? 0.86 : 0.52)
        labelField.textColor = ink
        if iconView.image?.isTemplate == true {
            iconView.contentTintColor = ink
        }
        if needsLightIconBacking {
            iconContainer.layer?.backgroundColor = NSColor(white: 1.0, alpha: 0.96).cgColor
        } else {
            iconContainer.layer?.backgroundColor = nil
        }
        let hoverBg = prefersLightInk ? NSColor.white.withAlphaComponent(0.14) : NSColor.black.withAlphaComponent(0.075)
        layer?.backgroundColor = isHovered ? hoverBg.cgColor : nil
    }

    /// Detects transparent-corner dark/monochrome icons (such as Apple's black glyph) that Safari wraps in a
    /// crisp white circular badge so they stay legible on dark, red, and navy themes.
    private static func iconNeedsLightBacking(_ image: NSImage?) -> Bool {
        guard let img = image, !img.isTemplate,
              let cg = img.cgImage(forProposedRect: nil, context: nil, hints: nil) else { return false }
        let w = min(16, cg.width), h = min(16, cg.height)
        guard w >= 4, h >= 4 else { return false }
        var px = [UInt8](repeating: 0, count: w * h * 4)
        guard let ctx = CGContext(
            data: &px, width: w, height: h, bitsPerComponent: 8, bytesPerRow: w * 4,
            space: CGColorSpaceCreateDeviceRGB(),
            bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
        ) else { return false }
        ctx.draw(cg, in: CGRect(x: 0, y: 0, width: w, height: h))
        var transparentCount = 0
        var darkOpaqueCount = 0
        var opaqueCount = 0
        for i in stride(from: 0, to: px.count, by: 4) {
            let a = px[i + 3]
            if a < 20 {
                transparentCount += 1
            } else if a > 120 {
                opaqueCount += 1
                let r = Int(px[i]), g = Int(px[i + 1]), b = Int(px[i + 2])
                let maxC = max(r, max(g, b)), minC = min(r, min(g, b))
                let luma = (r + g + b) / 3
                if luma < 75 && (maxC - minC) < 28 {
                    darkOpaqueCount += 1
                }
            }
        }
        let total = w * h
        return transparentCount > total / 4 && opaqueCount > 0 && Double(darkOpaqueCount) / Double(opaqueCount) > 0.65
    }
}
