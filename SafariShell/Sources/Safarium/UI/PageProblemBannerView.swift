import AppKit

/// Safari's page-problem notice, shown under the toolbar over the web content:
/// "This webpage was reloaded because a problem occurred." after a renderer crash, and
/// "This webpage is not responding." (with Reload) while the hang monitor reports the page stuck.
final class PageProblemBannerView: NSView {
    enum Kind: Equatable {
        case reloadedAfterCrash
        case unresponsive
    }

    private(set) var kind: Kind?
    private(set) var tabID: String?
    var onAction: ((Kind, String) -> Void)?

    private let background: NSView
    private let iconView = NSImageView()
    private let label = NSTextField(labelWithString: "")
    private let actionButton = NSButton(title: "Reload", target: nil, action: nil)
    private let closeButton = NSButton()
    private var hideWorkItem: DispatchWorkItem?

    override init(frame frameRect: NSRect) {
        if #available(macOS 26.0, *) {
            let glass = NSGlassEffectView()
            glass.cornerRadius = 17
            background = glass
        } else {
            let fx = NSVisualEffectView()
            fx.material = .popover
            fx.state = .active
            fx.blendingMode = .withinWindow
            fx.wantsLayer = true
            fx.layer?.cornerRadius = 17
            fx.layer?.cornerCurve = .continuous
            fx.layer?.masksToBounds = true
            background = fx
        }
        super.init(frame: frameRect)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        isHidden = true
        alphaValue = 0

        background.translatesAutoresizingMaskIntoConstraints = false
        addSubview(background)

        iconView.translatesAutoresizingMaskIntoConstraints = false
        iconView.image = NSImage(systemSymbolName: "exclamationmark.triangle.fill", accessibilityDescription: nil)
        iconView.symbolConfiguration = NSImage.SymbolConfiguration(pointSize: 12, weight: .semibold)
        iconView.contentTintColor = .systemOrange

        label.translatesAutoresizingMaskIntoConstraints = false
        label.font = NSFont.systemFont(ofSize: 13, weight: .regular)
        label.textColor = .labelColor
        label.lineBreakMode = .byTruncatingTail
        // Full sentence unless the window is too narrow (the banner's max width is required, 1000).
        label.setContentCompressionResistancePriority(.defaultHigh, for: .horizontal)
        label.setContentHuggingPriority(.required, for: .horizontal)

        actionButton.translatesAutoresizingMaskIntoConstraints = false
        actionButton.bezelStyle = .push
        actionButton.controlSize = .small
        actionButton.target = self
        actionButton.action = #selector(actionPressed)

        closeButton.translatesAutoresizingMaskIntoConstraints = false
        closeButton.isBordered = false
        closeButton.image = NSImage(systemSymbolName: "xmark", accessibilityDescription: "Close")
        closeButton.symbolConfiguration = NSImage.SymbolConfiguration(pointSize: 10, weight: .semibold)
        closeButton.contentTintColor = .secondaryLabelColor
        closeButton.target = self
        closeButton.action = #selector(closePressed)

        let stack = NSStackView(views: [iconView, label, actionButton, closeButton])
        stack.translatesAutoresizingMaskIntoConstraints = false
        stack.orientation = .horizontal
        stack.alignment = .centerY
        stack.spacing = 8
        stack.setCustomSpacing(12, after: label)
        addSubview(stack)

        NSLayoutConstraint.activate([
            background.leadingAnchor.constraint(equalTo: leadingAnchor),
            background.trailingAnchor.constraint(equalTo: trailingAnchor),
            background.topAnchor.constraint(equalTo: topAnchor),
            background.bottomAnchor.constraint(equalTo: bottomAnchor),
            heightAnchor.constraint(equalToConstant: 34),
            stack.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 14),
            stack.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -10),
            stack.centerYAnchor.constraint(equalTo: centerYAnchor),
            closeButton.widthAnchor.constraint(equalToConstant: 16),
        ])
    }

    required init?(coder: NSCoder) { fatalError() }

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
        isHidden = false
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.18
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
        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.18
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
