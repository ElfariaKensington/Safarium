import AppKit

/// Full-width macOS 27 Safari page-problem bar shown flush under the toolbar:
/// "This webpage was reloaded because a problem occurred." after a renderer crash, and
/// "This webpage is not responding." (with Reload) while the hang monitor reports the page stuck.
final class PageProblemBannerView: NSView {
    enum Kind: Equatable {
        case reloadedAfterCrash
        case unresponsive
    }

    static let barHeight: CGFloat = 36

    private(set) var kind: Kind?
    private(set) var tabID: String?
    var onAction: ((Kind, String) -> Void)?
    var onVisibilityChanged: (() -> Void)?

    private let bottomHairline = NSView()
    private let closeButton = NSButton()
    private let label = NSTextField(labelWithString: "")
    private let actionButton = NSButton(title: "Reload", target: nil, action: nil)
    private var hideWorkItem: DispatchWorkItem?

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.masksToBounds = true
        isHidden = true
        alphaValue = 0

        bottomHairline.translatesAutoresizingMaskIntoConstraints = false
        bottomHairline.wantsLayer = true
        addSubview(bottomHairline)

        closeButton.translatesAutoresizingMaskIntoConstraints = false
        closeButton.isBordered = false
        closeButton.bezelStyle = .regularSquare
        closeButton.image = NSImage(systemSymbolName: "xmark.circle.fill", accessibilityDescription: "Dismiss")
        closeButton.symbolConfiguration = NSImage.SymbolConfiguration(pointSize: 13.5, weight: .regular)
        closeButton.contentTintColor = .tertiaryLabelColor
        closeButton.target = self
        closeButton.action = #selector(closePressed)

        label.translatesAutoresizingMaskIntoConstraints = false
        label.font = NSFont.systemFont(ofSize: 12.5, weight: .regular)
        label.textColor = .labelColor
        label.lineBreakMode = .byTruncatingTail
        label.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        label.setContentHuggingPriority(.defaultLow, for: .horizontal)

        actionButton.translatesAutoresizingMaskIntoConstraints = false
        actionButton.bezelStyle = .push
        actionButton.controlSize = .small
        actionButton.target = self
        actionButton.action = #selector(actionPressed)
        actionButton.isHidden = true

        addSubview(closeButton)
        addSubview(label)
        addSubview(actionButton)

        NSLayoutConstraint.activate([
            closeButton.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 12),
            closeButton.centerYAnchor.constraint(equalTo: centerYAnchor),
            closeButton.widthAnchor.constraint(equalToConstant: 16),
            closeButton.heightAnchor.constraint(equalToConstant: 16),

            label.leadingAnchor.constraint(equalTo: closeButton.trailingAnchor, constant: 8),
            label.centerYAnchor.constraint(equalTo: centerYAnchor),
            label.trailingAnchor.constraint(lessThanOrEqualTo: actionButton.leadingAnchor, constant: -10),

            actionButton.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -12),
            actionButton.centerYAnchor.constraint(equalTo: centerYAnchor),

            bottomHairline.leadingAnchor.constraint(equalTo: leadingAnchor),
            bottomHairline.trailingAnchor.constraint(equalTo: trailingAnchor),
            bottomHairline.bottomAnchor.constraint(equalTo: bottomAnchor),
            bottomHairline.heightAnchor.constraint(equalToConstant: 0.5),
        ])

        applyAppearanceColors()
    }

    required init?(coder: NSCoder) { fatalError() }

    override var intrinsicContentSize: NSSize {
        NSSize(width: NSView.noIntrinsicMetric, height: Self.barHeight)
    }

    override func viewDidChangeEffectiveAppearance() {
        super.viewDidChangeEffectiveAppearance()
        applyAppearanceColors()
    }

    private func applyAppearanceColors() {
        let isDark = effectiveAppearance.bestMatch(from: [.darkAqua, .aqua]) == .darkAqua
        layer?.backgroundColor = (isDark ? NSColor.windowBackgroundColor : NSColor.white).cgColor
        bottomHairline.layer?.backgroundColor = (isDark
            ? NSColor.white.withAlphaComponent(0.10)
            : NSColor.black.withAlphaComponent(0.08)).cgColor
        closeButton.contentTintColor = isDark
            ? NSColor.white.withAlphaComponent(0.38)
            : NSColor(calibratedWhite: 0.62, alpha: 1.0)
    }

    func show(_ kind: Kind, tabID: String) {
        hideWorkItem?.cancel()
        self.kind = kind
        self.tabID = tabID
        switch kind {
        case .reloadedAfterCrash:
            label.stringValue = "This webpage was reloaded because a problem occurred."
            actionButton.isHidden = true
        case .unresponsive:
            label.stringValue = "This webpage is not responding."
            actionButton.isHidden = false
        }
        applyAppearanceColors()
        isHidden = false
        onVisibilityChanged?()
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.16
            animator().alphaValue = 1
        }
        if kind == .reloadedAfterCrash {
            let work = DispatchWorkItem { [weak self] in self?.dismiss() }
            hideWorkItem = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 8, execute: work)
        }
    }

    /// Hides the banner; with `kind`/`tabID` given, only when it is currently showing that notice.
    func dismiss(kind: Kind? = nil, tabID: String? = nil) {
        if let kind, self.kind != kind { return }
        if let tabID, self.tabID != tabID { return }
        hideWorkItem?.cancel()
        hideWorkItem = nil
        self.kind = nil
        self.tabID = nil
        if let onVisibilityChanged {
            alphaValue = 0
            isHidden = true
            onVisibilityChanged()
            return
        }
        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.16
            animator().alphaValue = 0
        }, completionHandler: { [weak self] in
            guard let self, self.kind == nil else { return }
            self.isHidden = true
        })
    }

    @objc private func actionPressed() {
        guard let kind, let tabID else { return }
        onAction?(kind, tabID)
        dismiss()
    }

    @objc private func closePressed() {
        dismiss()
    }
}
