import AppKit
import QuartzCore

// The Metal toolbar draws the button itself. This non-interactive view gives
// the shared controller a real anchor in the parent window's coordinate space.
final class ExtensionToolbarIconButton: NSView {
    override func hitTest(_ point: NSPoint) -> NSView? { nil }
    func setPopupActive(_ active: Bool) { }
}

struct BrowserExtensionItem {
    let id: String
    let name: String
    let version: String
    let popupURL: URL?
    let icon: NSImage?
}

struct AssetLoader {
    static let shared = AssetLoader()
    func symbol(named name: String, pointSize: CGFloat, weight: NSFont.Weight) -> NSImage? {
        NSImage(systemSymbolName: name, accessibilityDescription: nil)?
            .withSymbolConfiguration(.init(pointSize: pointSize, weight: weight))
    }
}

extension CAAnimation {
    func preferFullRefreshRate() {
        preferredFrameRateRange = CAFrameRateRange(minimum: 80, maximum: 120, preferred: 120)
    }
}

private let controller = ExtensionPopoverController()
private var owner: UnsafeRawPointer?
private var anchor: ExtensionToolbarIconButton?

// The child panel accepts keystrokes while the browser remains the main window.
@_cdecl("SafariumOwnsActivePanel")
public func ownsActivePanel(_ sender: UnsafeRawPointer) -> Bool {
    guard sender == owner, NSApp.isActive, let parent = anchor?.window,
          parent.isVisible, parent.isMainWindow else { return false }
    return controller.isShown || NSApp.keyWindow?.parent === parent
}

@_cdecl("SafariumCloseNativePanel")
public func closeNativePanel(_ sender: UnsafeRawPointer?) {
    guard sender == nil || sender == owner else { return }
    controller.close(restoreParentKey: false)
    anchor?.removeFromSuperview()
    anchor = nil
    owner = nil
}

@_cdecl("SafariumShowNativePanel")
public func showNativePanel(_ sender: UnsafeRawPointer, _ number: Int,
                            _ x: Double, _ y: Double, _ width: Double, _ height: Double,
                            _ identifier: UnsafePointer<CChar>, _ title: UnsafePointer<CChar>,
                            _ version: UnsafePointer<CChar>, _ popup: UnsafePointer<CChar>?,
                            _ dark: Bool, _ incognito: Bool,
                            _ create: @convention(block) (Double, Double, UnsafeMutableRawPointer) -> UnsafeMutableRawPointer?,
                            _ finish: @escaping @convention(block) (Bool) -> Void) -> Bool {
    guard let parent = NSApp.window(withWindowNumber: number), let content = parent.contentView,
          width > 0, height > 0 else { return false }
    closeNativePanel(nil)
    let bounds = content.bounds
    let rect = NSRect(x: bounds.minX + x, y: content.isFlipped ? bounds.minY + y : bounds.maxY - y - height,
                      width: width, height: height)
    let button = ExtensionToolbarIconButton(frame: rect)
    button.autoresizingMask = [.minYMargin, .maxXMargin]
    content.addSubview(button)
    owner = sender
    anchor = button
    let item = BrowserExtensionItem(id: String(cString: identifier), name: String(cString: title),
                                    version: String(cString: version),
                                    popupURL: popup.flatMap { URL(string: String(cString: $0)) }, icon: nil)
    controller.persistPopupSizes = !incognito
    controller.onCloseExtensionPopup = { [weak button] _ in
        button?.removeFromSuperview()
        if anchor === button { anchor = nil; owner = nil }
        finish(false)
    }
    controller.onRemoveExtension = { _ in finish(true) }
    controller.toggleExtensionPopup(for: item, relativeTo: button, isDark: dark) { w, h, host in
        guard let view = create(w, h, Unmanaged.passUnretained(host).toOpaque()) else { return nil }
        return Unmanaged<NSView>.fromOpaque(view).takeUnretainedValue()
    }
    return true
}
