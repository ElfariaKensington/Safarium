import AppKit
import SwiftUI

struct DescribedExtensionGlassButton: NSViewRepresentable {
    enum Emphasis {
        case regular, primary, destructive
    }

    var title: String
    var symbol: String? = nil
    var emphasis: Emphasis = .regular
    var keyEquivalent = ""
    var controlSize: NSControl.ControlSize = .regular
    var action: () -> Void

    @Environment(\.isEnabled) private var isEnabled

    final class Coordinator: NSObject {
        var action: () -> Void = {}
        @objc func activate() { action() }
    }

    func makeCoordinator() -> Coordinator { Coordinator() }

    func makeNSView(context: Context) -> NSButton {
        let button = NSButton(title: "", target: context.coordinator, action: #selector(Coordinator.activate))
        button.bezelStyle = .glass
        return button
    }

    func updateNSView(_ button: NSButton, context: Context) {
        context.coordinator.action = action
        button.controlSize = controlSize
        button.isEnabled = isEnabled
        button.keyEquivalent = keyEquivalent
        button.keyEquivalentModifierMask = []
        button.setAccessibilityLabel(title)
        if let symbol {
            button.title = ""
            button.image = NSImage(systemSymbolName: symbol, accessibilityDescription: nil)
            button.imagePosition = .imageOnly
        } else {
            button.title = title
            button.image = nil
        }
        switch emphasis {
        case .regular: button.bezelColor = nil
        case .primary: button.bezelColor = .controlAccentColor
        case .destructive: button.bezelColor = .systemRed.withAlphaComponent(0.22)
        }
    }

    func sizeThatFits(_ proposal: ProposedViewSize, nsView: NSButton, context: Context) -> CGSize? {
        if symbol != nil {
            let size: CGFloat = controlSize == .small ? 25 : 34
            return CGSize(width: size, height: size)
        }
        return nsView.intrinsicContentSize
    }
}

struct DescribedExtensionGlassPopup<Selection: Hashable>: NSViewRepresentable {
    var label: String
    var options: [Selection]
    var title: (Selection) -> String
    @Binding var selection: Selection

    @Environment(\.isEnabled) private var isEnabled

    final class Coordinator: NSObject {
        var select: (Int) -> Void = { _ in }

        @objc func activate(_ sender: NSPopUpButton) {
            select(sender.indexOfSelectedItem)
        }
    }

    func makeCoordinator() -> Coordinator { Coordinator() }

    func makeNSView(context: Context) -> NSPopUpButton {
        let popup = NSPopUpButton(frame: .zero, pullsDown: false)
        popup.bezelStyle = .glass
        popup.controlSize = .small
        popup.target = context.coordinator
        popup.action = #selector(Coordinator.activate(_:))
        return popup
    }

    func updateNSView(_ popup: NSPopUpButton, context: Context) {
        let titles = options.map(title)
        if popup.itemTitles != titles {
            popup.removeAllItems()
            popup.addItems(withTitles: titles)
        }
        popup.selectItem(at: options.firstIndex(of: selection) ?? -1)
        popup.isEnabled = isEnabled
        popup.setAccessibilityLabel(label)
        context.coordinator.select = { index in
            if options.indices.contains(index) { selection = options[index] }
        }
    }

    func sizeThatFits(_ proposal: ProposedViewSize, nsView: NSPopUpButton, context: Context) -> CGSize? {
        nsView.intrinsicContentSize
    }
}

struct DescribedExtensionGlassSurface: NSViewRepresentable {
    var cornerRadius: CGFloat
    var tinted = false

    func makeNSView(context: Context) -> NSGlassEffectView {
        let glass = NSGlassEffectView()
        glass.style = .regular
        glass.setAccessibilityElement(false)
        return glass
    }

    func updateNSView(_ glass: NSGlassEffectView, context: Context) {
        glass.cornerRadius = cornerRadius
        glass.tintColor = tinted ? .controlBackgroundColor.withAlphaComponent(0.42) : nil
    }
}

extension View {
    func describedExtensionGlassField(focused: Bool, cornerRadius: CGFloat = 18) -> some View {
        let outline = RoundedRectangle(cornerRadius: cornerRadius, style: .continuous)
        return self
            .focusEffectDisabled()
            .padding(.horizontal, 14)
            .padding(.vertical, 9)
            .background {
                DescribedExtensionGlassSurface(cornerRadius: cornerRadius, tinted: true)
                    .allowsHitTesting(false)
                    .accessibilityHidden(true)
            }
            .overlay {
                outline.strokeBorder(focused ? Color.accentColor.opacity(0.68) : .primary.opacity(0.12),
                                     lineWidth: focused ? 1.5 : 0.75)
                    .allowsHitTesting(false)
            }
    }
}
