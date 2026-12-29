import AppKit
import ImageIO
import VisionKit

// The web view draws the media. VisionKit handles text selection and supplies
// the system actions for each detected address. Keep their hit regions separate
// so a drag can start on the address itself, just as it can on ordinary text.
@MainActor
final class LiveTextView: NSView, ImageAnalysisOverlayViewDelegate {
    let overlay = ImageAnalysisOverlayView()
    private let detectors = ImageAnalysisOverlayView()
    private let disclosure = NSButton()
    private var address: NSRect?
    private var showingActions = false

    init(frame: NSRect, analysis: ImageAnalysis) {
        super.init(frame: frame)
        detectors.preferredInteractionTypes = [.textSelection, .dataDetectors]
        detectors.alphaValue = 0
        detectors.delegate = self
        overlay.preferredInteractionTypes = .textSelection
        overlay.delegate = self
        for view in [detectors, overlay] {
            view.frame = bounds
            addSubview(view)
            view.analysis = analysis
            view.setSupplementaryInterfaceHidden(true, animated: false)
        }
        disclosure.isBordered = false
        disclosure.title = ""
        disclosure.imagePosition = .imageOnly
        disclosure.image = NSImage(systemSymbolName: "chevron.down.square.fill",
                                   accessibilityDescription: "Show actions")
        disclosure.imageScaling = .scaleProportionallyUpOrDown
        disclosure.contentTintColor = NSColor(white: 0.25, alpha: 0.88)
        disclosure.target = self
        disclosure.action = #selector(showActions)
        disclosure.isHidden = true
        addSubview(disclosure)
        addTrackingArea(NSTrackingArea(rect: .zero,
            options: [.activeInKeyWindow, .inVisibleRect, .mouseMoved, .mouseEnteredAndExited],
            owner: self, userInfo: nil))
    }

    required init?(coder: NSCoder) { nil }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        guard window != nil else { return }
        // VisionKit installs its supplementary controls when attached.
        // Apply this after that layout, including when the pointer is still.
        DispatchQueue.main.async { [weak self] in
            guard let self, let window = self.window else { return }
            self.overlay.setSupplementaryInterfaceHidden(true, animated: false)
            if window.isKeyWindow {
                self.track(self.convert(window.mouseLocationOutsideOfEventStream, from: nil))
            }
        }
    }

    // VisionKit's queries measure from the top left of the image.
    private func imagePoint(_ point: NSPoint) -> NSPoint {
        NSPoint(x: point.x, y: bounds.maxY - point.y)
    }

    private func addressRect(at point: NSPoint) -> NSRect? {
        guard bounds.contains(point), detectors.hasDataDetector(at: imagePoint(point)),
              let target = detectors.hitTest(point) else { return nil }
        let rect = target.convert(target.bounds, to: self)
        if rect != bounds { return rect.contains(point) ? rect : nil }

        // VisionKit can return the whole overlay for a link. Measure the
        // detector under the pointer once, then reuse the highlighted rect.
        func edge(_ dx: CGFloat, _ dy: CGFloat) -> CGPoint {
            var p = point
            for step: CGFloat in [4, 1] {
                while true {
                    let next = CGPoint(x: p.x + dx * step, y: p.y + dy * step)
                    guard bounds.contains(next), detectors.hasDataDetector(at: imagePoint(next)) else { break }
                    p = next
                }
            }
            return p
        }
        let left = edge(-1, 0).x, bottom = edge(0, -1).y
        return CGRect(x: left, y: bottom, width: edge(1, 0).x - left + 1,
                      height: edge(0, 1).y - bottom + 1).intersection(bounds)
    }

    // Safari encloses both the recognized run and its trailing disclosure
    // in one short-dashed outline. The visual glyph is smaller than its hit area.
    private func buttonFrame(for rect: NSRect) -> NSRect {
        let x = rect.maxX + 20 <= bounds.maxX ? rect.maxX : max(0, rect.minX - 20)
        return NSRect(x: x, y: rect.midY - 9, width: 18, height: 18)
    }

    private func outline(for rect: NSRect) -> NSRect {
        rect.union(buttonFrame(for: rect)).insetBy(dx: -1.5, dy: -2)
    }

    override func draw(_ dirtyRect: NSRect) {
        guard let address else { return }
        let path = NSBezierPath(roundedRect: outline(for: address), xRadius: 3, yRadius: 3)
        path.lineWidth = 2
        path.setLineDash([3, 1], count: 2, phase: 0)
        NSColor.black.withAlphaComponent(0.22).setStroke()
        path.stroke()
    }

    private func highlight(_ rect: NSRect?) {
        guard address != rect, !showingActions else { return }
        address = rect
        if let rect { disclosure.frame = buttonFrame(for: rect) }
        disclosure.isHidden = rect == nil
        needsDisplay = true
    }

    private func track(_ point: NSPoint) {
        if let address, outline(for: address).contains(point) { return }
        highlight(overlay.hasActiveTextSelection ? nil : addressRect(at: point))
    }

    override func mouseEntered(with event: NSEvent) { track(convert(event.locationInWindow, from: nil)) }
    override func mouseMoved(with event: NSEvent) { track(convert(event.locationInWindow, from: nil)) }
    override func mouseExited(with event: NSEvent) { highlight(nil) }

    func textSelectionDidChange(_ view: ImageAnalysisOverlayView) {
        if view === overlay, view.hasActiveTextSelection { highlight(nil) }
    }

    func copySelection(to pasteboard: NSPasteboard) -> Bool {
        let text = overlay.selectedText
        guard !text.isEmpty else { return false }
        pasteboard.clearContents()
        return pasteboard.setString(text, forType: .string)
    }

    override func hitTest(_ point: NSPoint) -> NSView? {
        let local = convert(point, from: superview)
        guard bounds.contains(local) else { return nil }
        switch NSApp.currentEvent?.type {
        case .scrollWheel, .magnify, .rotate, .swipe, .gesture, .otherMouseDown, .otherMouseUp:
            return nil
        case .rightMouseDown:
            if detectors.hasDataDetector(at: imagePoint(local)) { return detectors.hitTest(local) }
        default: break
        }
        if let address, buttonFrame(for: address).contains(local) { return disclosure }
        return overlay.hasText(at: imagePoint(local)) ? overlay.hitTest(local) : nil
    }

    @objc private func showActions() {
        guard let address, let window else { return }
        // Ask the same VisionKit responder as a context click on the link.
        // Deliver locally, without posting an event to the app or page.
        let point = NSPoint(x: address.maxX - 1, y: address.midY)
        guard let target = detectors.hitTest(point),
              let event = NSEvent.mouseEvent(with: .rightMouseDown, location: convert(point, to: nil),
                  modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime,
                  windowNumber: window.windowNumber, context: nil, eventNumber: 0, clickCount: 1, pressure: 1)
        else { return }
        showingActions = true
        target.rightMouseDown(with: event)
        showingActions = false
        track(convert(window.mouseLocationOutsideOfEventStream, from: nil))
    }

    func overlayView(_ view: ImageAnalysisOverlayView, updatedMenuFor menu: NSMenu,
                     for event: NSEvent, at point: CGPoint) -> NSMenu {
        // Keep the system detector and Look Up groups on disclosure. A
        // secondary click gets the full text selection context menu.
        if showingActions, view === detectors {
            let separators = menu.items.indices.filter { menu.items[$0].isSeparatorItem }
            if separators.count >= 2 {
                while menu.numberOfItems > separators[1] { menu.removeItem(at: menu.numberOfItems - 1) }
            }
        }
        return menu
    }
}

// 'crop' is relative to the original, unscaled viewport including its top
// inset. A CEF navigation frame never includes native chrome or other windows.
private func mediaImage(_ data: Data, crop: CGRect) -> CGImage? {
    guard let source = CGImageSourceCreateWithData(data as CFData, nil),
          let image = CGImageSourceCreateImageAtIndex(source, 0, nil) else { return nil }
    let pixels = crop.applying(.init(scaleX: CGFloat(image.width), y: CGFloat(image.height)))
    return image.cropping(to: pixels.integral)
}

@MainActor
private final class LiveTextPresentation {
    var view: LiveTextView?
    private var task: Task<Void, Never>?

    func clear() {
        task?.cancel()
        task = nil
        view?.removeFromSuperview()
        view = nil
    }

    func analyze(_ data: Data, crop: CGRect, window: NSWindow, rect: NSRect) {
        clear()
        task = Task { [weak self, weak window] in
            let image = await Task.detached(priority: .userInitiated) {
                mediaImage(data, crop: crop)
            }.value
            guard let image, !Task.isCancelled,
                  let analysis = try? await ImageAnalyzer().analyze(image, orientation: .up, configuration: .init(.text)),
                  !Task.isCancelled, analysis.hasResults(for: .text),
                  let self, let host = window?.contentView else { return }
            let frame = NSRect(x: host.bounds.minX + rect.minX,
                               y: host.isFlipped ? host.bounds.minY + rect.minY : host.bounds.maxY - rect.maxY,
                               width: rect.width, height: rect.height)
            let next = LiveTextView(frame: frame, analysis: analysis)
            host.addSubview(next, positioned: .above, relativeTo: nil)
            view = next
        }
    }
}

@MainActor
@_cdecl("SafariumCreateLiveText")
public func createLiveText() -> UnsafeMutableRawPointer? {
    guard ImageAnalyzer.isSupported else { return nil }
    return Unmanaged.passRetained(LiveTextPresentation()).toOpaque()
}

@MainActor
@_cdecl("SafariumClearLiveText")
public func clearLiveText(_ owner: UnsafeMutableRawPointer, _ release: Bool) {
    let handle = Unmanaged<LiveTextPresentation>.fromOpaque(owner)
    handle.takeUnretainedValue().clear()
    if release { handle.release() }
}

@MainActor
@_cdecl("SafariumAnalyzeLiveText")
public func analyzeLiveText(_ owner: UnsafeMutableRawPointer, _ number: Int, _ bytes: UnsafePointer<UInt8>, _ count: Int,
                            _ x: Double, _ y: Double, _ w: Double, _ h: Double,
                            _ cropX: Double, _ cropY: Double, _ cropWidth: Double, _ cropHeight: Double) {
    guard let window = NSApp.window(withWindowNumber: number) else { return }
    let presentation = Unmanaged<LiveTextPresentation>.fromOpaque(owner).takeUnretainedValue()
    presentation.analyze(Data(bytes: bytes, count: count),
                         crop: CGRect(x: cropX, y: cropY, width: cropWidth, height: cropHeight),
                         window: window, rect: NSRect(x: x, y: y, width: w, height: h))
}

@MainActor
@_cdecl("SafariumEditLiveText")
public func editLiveText(_ owner: UnsafeMutableRawPointer, _ command: Int32) -> Bool {
    let presentation = Unmanaged<LiveTextPresentation>.fromOpaque(owner).takeUnretainedValue()
    guard let view = presentation.view, view.overlay.hasActiveTextSelection else { return false }
    let overlay = view.overlay
    switch command {
    case 0:
        overlay.resetSelection()
    case 1:
        return view.copySelection(to: .general)
    case 2:
        let text = overlay.text
        overlay.selectedRanges = [text.startIndex..<text.endIndex]
    default: return false
    }
    return true
}
