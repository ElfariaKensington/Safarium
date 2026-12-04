import AppKit

/// Provider settings built from the same controls and rows as the other Settings panes.
@MainActor
final class DescribedExtensionProviderSettings: NSStackView {
    var onLayoutChanged: (() -> Void)?
    private var provider: DescribedExtensionProvider
    private let feature: AIProviderFeature
    private let providerPopup: NSPopUpButton
    private let model: NSTextField
    private let cliModelPopup: NSPopUpButton
    private let thinkingPopup: NSPopUpButton
    private let endpoint: NSTextField
    private let key: NSTextField
    private let saveButton: NSButton
    private let status = NSTextField(wrappingLabelWithString: "")
    private let cliIcon = NSImageView()
    private let cliLabel = NSTextField(wrappingLabelWithString: "")
    private var cliModelOptions: [CLIModelOption] = []
    private var cliModelLoadTask: Task<Void, Never>?
    private var cliModelRow: NSView!
    private var thinkingRow: NSView!
    /// Levels behind `thinkingPopup`'s items ("" = the CLI's default).
    private var thinkingItems: [String] = []
    private var cliRow: NSView!
    private var modelRow: NSView!
    private var endpointRow: NSView!
    private var keyRow: NSView!
    private var actionsRow: NSView!

    init(feature: AIProviderFeature, popup: NSPopUpButton, cliModelPopup: NSPopUpButton, thinkingPopup: NSPopUpButton, model: NSTextField, endpoint: NSTextField, key: NSTextField,
         saveButton: NSButton, makeRow: (String?, NSView) -> NSView) {
        self.feature = feature
        self.provider = DescribedExtensionProvider.selected(for: feature)
        self.providerPopup = popup
        self.cliModelPopup = cliModelPopup
        self.thinkingPopup = thinkingPopup
        self.model = model
        self.endpoint = endpoint
        self.key = key
        self.saveButton = saveButton
        super.init(frame: .zero)
        translatesAutoresizingMaskIntoConstraints = false
        orientation = .vertical
        alignment = .leading
        spacing = 0
        detachesHiddenViews = true
        append(makeRow(feature == .notifyMe ? "Notify Me provider:" : "Extension provider:", popup), spacing: 10)

        cliModelRow = makeRow("Model:", cliModelPopup)
        append(cliModelRow, spacing: 10)
        thinkingRow = makeRow("Thinking:", thinkingPopup)
        append(thinkingRow, spacing: 10)

        cliIcon.translatesAutoresizingMaskIntoConstraints = false
        cliIcon.symbolConfiguration = NSImage.SymbolConfiguration(pointSize: 12, weight: .semibold)
        NSLayoutConstraint.activate([
            cliIcon.widthAnchor.constraint(equalToConstant: 14),
            cliIcon.heightAnchor.constraint(equalToConstant: 14),
        ])
        cliLabel.font = NSFont.systemFont(ofSize: 12)
        cliLabel.textColor = .secondaryLabelColor
        cliLabel.preferredMaxLayoutWidth = 274
        cliLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        let cliStack = NSStackView(views: [cliIcon, cliLabel])
        cliStack.orientation = .horizontal
        cliStack.alignment = .firstBaseline
        cliStack.spacing = 6
        cliRow = makeRow("Connection:", cliStack)
        append(cliRow, spacing: 10)

        modelRow = makeRow("Model ID:", model)
        append(modelRow, spacing: 10)
        endpointRow = makeRow("API endpoint:", endpoint)
        append(endpointRow, spacing: 10)
        keyRow = makeRow("API key:", key)
        append(keyRow, spacing: 8)
        saveButton.target = self
        saveButton.action = #selector(save)
        status.font = NSFont.systemFont(ofSize: 11.5)
        status.textColor = .secondaryLabelColor
        status.preferredMaxLayoutWidth = 250
        status.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        let actions = NSStackView(views: [saveButton, status])
        actions.spacing = 10
        actions.alignment = .centerY
        actionsRow = makeRow(nil, actions)
        append(actionsRow, spacing: 0)
        load(autoSaveCLI: false)
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

    private func append(_ row: NSView, spacing: CGFloat) {
        addArrangedSubview(row)
        row.widthAnchor.constraint(equalTo: widthAnchor).isActive = true
        setCustomSpacing(spacing, after: row)
    }

    static func providerOptions(for feature: AIProviderFeature) -> [String] {
        let providers = DescribedExtensionProvider.allCases.map(\.title)
        return feature == .notifyMe ? ["Same as Describe an Extension"] + providers : providers
    }

    static func providerIndex(for feature: AIProviderFeature) -> Int {
        if feature == .notifyMe, DescribedExtensionProvider.selection(for: feature) == nil { return 0 }
        let index = DescribedExtensionProvider.allCases.firstIndex(of: .selected(for: feature)) ?? 0
        return feature == .notifyMe ? index + 1 : index
    }

    func selectProvider(at index: Int) {
        if feature == .notifyMe && index == 0 {
            DescribedExtensionProvider.useSharedSettings()
            provider = DescribedExtensionProvider.selected
        } else {
            let providerIndex = feature == .notifyMe ? index - 1 : index
            guard DescribedExtensionProvider.allCases.indices.contains(providerIndex) else { return }
            provider = DescribedExtensionProvider.allCases[providerIndex]
        }
        load(autoSaveCLI: true)
        onLayoutChanged?()
    }

    func selectCLIModel(at index: Int) {
        guard provider.isCLI, cliModelOptions.indices.contains(index) else { return }
        let option = cliModelOptions[index]
        if provider.usesThinkingFlag {
            provider.saveCLIModel(option.id, for: feature)
            // Keep the chosen level only if the new model accepts it.
            let level = provider.thinkingLevel(for: feature)
            if !level.isEmpty, !option.thinkingLevels.contains(level) { provider.saveThinkingLevel("", for: feature) }
        } else if option.thinkingLevels.isEmpty {
            provider.saveCLIModel(option.id, for: feature)
        } else {
            // Antigravity: the level is part of the model ID; keep the current level when the new model has it.
            let current = DescribedExtensionProvider.splitThinkingSuffix(provider.model(for: feature))?.level
            let level = current.flatMap { option.thinkingLevels.contains($0) ? $0 : nil }
                ?? option.defaultThinking ?? option.thinkingLevels.last ?? ""
            provider.saveCLIModel("\(option.id)-\(level)", for: feature)
        }
        populateThinkingPopup()
        onLayoutChanged?()
    }

    func selectThinking(at index: Int) {
        guard provider.isCLI, thinkingItems.indices.contains(index),
              let option = selectedCLIModelOption, !option.thinkingLevels.isEmpty else { return }
        let level = thinkingItems[index]
        if provider.usesThinkingFlag {
            provider.saveThinkingLevel(level, for: feature)
        } else {
            provider.saveCLIModel("\(option.id)-\(level)", for: feature)
        }
    }

    private var selectedCLIModelOption: CLIModelOption? {
        let i = cliModelPopup.indexOfSelectedItem
        return cliModelOptions.indices.contains(i) ? cliModelOptions[i] : nil
    }

    private func populateThinkingPopup() {
        guard provider.isCLI, provider.isCLIInstalled, let option = selectedCLIModelOption, !option.thinkingLevels.isEmpty else {
            thinkingRow.isHidden = true
            thinkingItems = []
            return
        }
        let selected: String
        var items: [String] = []
        var titles: [String] = []
        if provider.usesThinkingFlag {
            items.append("")
            titles.append(option.defaultThinking.map { "Default (\(CLIModelOption.thinkingTitle($0)))" } ?? "Default")
            selected = provider.thinkingLevel(for: feature)
        } else {
            selected = DescribedExtensionProvider.splitThinkingSuffix(provider.model(for: feature))?.level
                ?? option.defaultThinking ?? ""
        }
        for level in option.thinkingLevels {
            items.append(level)
            titles.append(CLIModelOption.thinkingTitle(level))
        }
        thinkingItems = items
        thinkingPopup.removeAllItems()
        thinkingPopup.addItems(withTitles: titles)
        thinkingPopup.selectItem(at: items.firstIndex(of: selected) ?? 0)
        thinkingRow.isHidden = false
    }

    private func load(autoSaveCLI: Bool) {
        cliModelLoadTask?.cancel()
        cliModelLoadTask = nil
        if feature == .notifyMe && providerPopup.indexOfSelectedItem == 0 {
            for row in [cliRow, cliModelRow, thinkingRow, modelRow, endpointRow, keyRow, actionsRow] {
                row?.isHidden = true
            }
            return
        }
        if provider.isCLI {
            cliRow.isHidden = false
            modelRow.isHidden = true
            endpointRow.isHidden = true
            keyRow.isHidden = true
            updateCLIStatus(autoSave: autoSaveCLI)
            return
        }
        cliModelRow.isHidden = true
        thinkingRow.isHidden = true
        cliRow.isHidden = true
        modelRow.isHidden = false
        endpointRow.isHidden = !provider.editableEndpoint
        keyRow.isHidden = false
        actionsRow.isHidden = false
        saveButton.title = "Save Provider"
        model.stringValue = provider.model(for: feature)
        endpoint.stringValue = provider.endpoint(for: feature)
        key.placeholderString = provider.requiresKey ? "API key" : "API key (optional)"
        status.stringValue = ""
        status.isHidden = true
        do { key.stringValue = try provider.apiKey(for: feature) }
        catch { key.stringValue = ""; showStatus(error.localizedDescription, failed: true) }
    }

    private func updateCLIStatus(autoSave: Bool) {
        if provider.isCLIInstalled {
            cliModelRow.isHidden = false
            populateCLIModelPopup(with: provider.cachedOrDefaultCLIModels)
            let activeProvider = provider
            cliModelLoadTask = Task { [weak self] in
                let fetched = await activeProvider.fetchCLIModels()
                guard !Task.isCancelled else { return }
                await MainActor.run {
                    guard let self, self.provider == activeProvider else { return }
                    self.populateCLIModelPopup(with: fetched)
                    self.onLayoutChanged?()
                }
            }
            cliIcon.image = NSImage(systemSymbolName: "checkmark.circle.fill", accessibilityDescription: "Connected")
            cliIcon.contentTintColor = .systemGreen
            cliLabel.stringValue = "Connected — uses your signed-in \(provider.title) account with no API key."
            actionsRow.isHidden = true
            status.stringValue = ""
            status.isHidden = true
            if autoSave || DescribedExtensionProvider.selection(for: feature) != provider {
                try? provider.save(model: "", endpoint: "", key: "", for: feature)
            }
        } else {
            cliModelRow.isHidden = true
            thinkingRow.isHidden = true
            cliIcon.image = NSImage(systemSymbolName: "exclamationmark.circle.fill", accessibilityDescription: "Not installed")
            cliIcon.contentTintColor = .systemOrange
            cliLabel.stringValue = "\(provider.title) was not found on this Mac. Install it and click Check Again."
            saveButton.title = "Check Again"
            actionsRow.isHidden = false
            status.stringValue = ""
            status.isHidden = true
        }
    }

    private func populateCLIModelPopup(with options: [CLIModelOption]) {
        var resolved = options.isEmpty ? [CLIModelOption(id: "", title: "Automatic (default)")] : options
        let savedModel = provider.model(for: feature).trimmingCharacters(in: .whitespacesAndNewlines)
        // Antigravity stores the full per-level ID; its popup lists one entry per model.
        func matches(_ option: CLIModelOption) -> Bool {
            if option.id == savedModel { return true }
            guard !provider.usesThinkingFlag, !option.thinkingLevels.isEmpty,
                  let split = DescribedExtensionProvider.splitThinkingSuffix(savedModel) else { return false }
            return split.base == option.id && option.thinkingLevels.contains(split.level)
        }
        if !savedModel.isEmpty, !resolved.contains(where: matches) {
            resolved.append(CLIModelOption(id: savedModel, title: savedModel))
        }
        cliModelOptions = resolved
        cliModelPopup.removeAllItems()
        cliModelPopup.addItems(withTitles: resolved.map(\.title))
        let idx = resolved.firstIndex(where: matches) ?? 0
        cliModelPopup.selectItem(at: idx)
        populateThinkingPopup()
    }

    @objc private func save() {
        if provider.isCLI {
            updateCLIStatus(autoSave: true)
            if !provider.isCLIInstalled {
                showStatus("\(provider.title) is not installed on this Mac.", failed: true)
            }
            onLayoutChanged?()
            return
        }
        do {
            try provider.save(model: model.stringValue, endpoint: endpoint.stringValue, key: key.stringValue, for: feature)
            showStatus("Saved", failed: false)
        } catch { showStatus(error.localizedDescription, failed: true) }
        onLayoutChanged?()
    }

    private func showStatus(_ text: String, failed: Bool) {
        status.stringValue = text
        status.textColor = failed ? .systemRed : .secondaryLabelColor
        status.isHidden = false
    }
}
