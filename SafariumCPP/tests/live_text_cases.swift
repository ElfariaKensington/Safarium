import AppKit
import VisionKit

// Own a local image and a private pasteboard. Capture the actual system menu
// in the delegate before it opens, so this never interacts with a user's apps.
@MainActor
private final class MenuCapture: ImageAnalysisOverlayViewDelegate {
    let host: LiveTextView
    var actions = [NSMenuItem]()

    init(host: LiveTextView) { self.host = host }

    func overlayView(_ view: ImageAnalysisOverlayView, updatedMenuFor menu: NSMenu,
                     for event: NSEvent, at point: CGPoint) -> NSMenu {
        actions = host.overlayView(view, updatedMenuFor: menu, for: event, at: point)
            .items.filter { !$0.isSeparatorItem }
        return NSMenu()
    }
}

@main
struct LiveTextTests {
    @MainActor static func main() async throws {
        guard ImageAnalyzer.isSupported else { exit(77) }
        _ = NSApplication.shared
        let size = NSSize(width: 720, height: 400)
        let image = NSImage(size: size, flipped: false) { rect in
            NSColor.white.setFill()
            rect.fill()
            let attributes: [NSAttributedString.Key: Any] = [.font: NSFont.systemFont(ofSize: 36),
                                                             .foregroundColor: NSColor.black]
            ("Morning at the museum" as NSString).draw(at: NSPoint(x: 40, y: 290), withAttributes: attributes)
            ("https://example.com" as NSString).draw(at: NSPoint(x: 40, y: 100), withAttributes: attributes)
            return true
        }
        let analysis = try await ImageAnalyzer().analyze(image, orientation: .up, configuration: .init(.text))
        let window = NSWindow(contentRect: NSRect(origin: .zero, size: size), styleMask: [.titled],
                              backing: .buffered, defer: false)
        window.alphaValue = 0
        window.ignoresMouseEvents = true
        window.orderBack(nil)
        defer { window.orderOut(nil) }
        let root = window.contentView!
        let view = LiveTextView(frame: root.bounds, analysis: analysis)
        root.addSubview(view)
        let capture = MenuCapture(host: view)
        let detectors = view.subviews.compactMap { $0 as? ImageAnalysisOverlayView }
            .first { $0.preferredInteractionTypes.contains(.dataDetectors) }!
        detectors.delegate = capture
        let link = NSPoint(x: 123, y: 120)
        for _ in 0..<100 {
            if detectors.hasDataDetector(at: NSPoint(x: link.x, y: size.height - link.y)) { break }
            try await Task.sleep(for: .milliseconds(20))
        }
        func move(_ point: NSPoint) {
            view.mouseMoved(with: NSEvent.mouseEvent(with: .mouseMoved, location: view.convert(point, to: nil),
                modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime,
                windowNumber: window.windowNumber, context: nil, eventNumber: 0, clickCount: 0, pressure: 0)!)
        }
        let background = NSPoint(x: 620, y: 170)
        precondition(view.hitTest(background) == nil)
        precondition(view.hitTest(link)?.isDescendant(of: view.overlay) == true)
        move(link)
        let button = view.subviews.compactMap { $0 as? NSButton }.first!
        precondition(!button.isHidden && button.frame.minX > link.x)
        let arrow = NSPoint(x: button.frame.midX, y: button.frame.midY)
        move(arrow)
        precondition(view.hitTest(arrow) === button)
        button.performClick(nil)
        precondition(capture.actions.count >= 2 && capture.actions.allSatisfy { $0.action != nil })
        move(background)
        precondition(button.isHidden && view.hitTest(arrow) == nil)
        let pasteboard = NSPasteboard.withUniqueName()
        defer { pasteboard.releaseGlobally() }
        let text = view.overlay.text
        let range = text.range(of: "Morning")!
        view.overlay.selectedRanges = [range]
        precondition(view.copySelection(to: pasteboard) && pasteboard.string(forType: .string) == "Morning")
        view.overlay.resetSelection()
        precondition(!view.copySelection(to: pasteboard) && pasteboard.string(forType: .string) == "Morning")
        print("Live Text selection, copy, passthrough, disclosure and menu actions passed")
    }
}
