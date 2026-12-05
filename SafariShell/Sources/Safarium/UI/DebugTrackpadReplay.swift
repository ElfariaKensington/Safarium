import AppKit
import BrowserCore

/// SAFARIUM_SCROLL_DEBUG=1: scroll/overshoot diagnostics appended to /tmp/safarium-scroll.log
/// (the app's os_log output is not visible in `log show`).
enum ScrollDebugLog {
    private static let file: UnsafeMutablePointer<FILE>? = {
        guard ProcessInfo.processInfo.environment["SAFARIUM_SCROLL_DEBUG"] != nil else { return nil }
        return fopen("/tmp/safarium-scroll.log", "a")
    }()
    static var isEnabled: Bool { file != nil }
    static func write(_ line: String) {
        guard let f = file else { return }
        // Trailing host time (CACurrentMediaTime clock, same as wrec's t0.txt) so log lines line up with recorded frames.
        let body = line.hasSuffix("\n") ? String(line.dropLast()) : line
        fputs(String(format: "%@ t=%.4f\n", body, CACurrentMediaTime()), f)
        fflush(f)
    }
}

/// SAFARIUM_SWIPE_DEBUG=1: back/forward swipe lifecycle logs appended to /tmp/safarium-swipe.log
/// with the same `CACurrentMediaTime()` clock as `SAFARIUM_FREEZE_DEBUG` and `wrec`.
enum SwipeDebugLog {
    private static let file: UnsafeMutablePointer<FILE>? = {
        guard ProcessInfo.processInfo.environment["SAFARIUM_SWIPE_DEBUG"] != nil else { return nil }
        return fopen("/tmp/safarium-swipe.log", "a")
    }()
    static var isEnabled: Bool { file != nil }
    static func write(_ msg: String) {
        guard let f = file else { return }
        let line = String(format: "[swipe] %.3f %@\n", CACurrentMediaTime(), msg)
        fputs(line, f)
        fflush(f)
    }
}

/// Debug-only (SAFARIUM_SCROLL_DEBUG): synthesizes a 120 Hz precise trackpad gesture and posts it to the app's own
/// event queue. Spec: "<fingerDy> <fingerFrames> <momentumDy0> <decay> [xFrac yFrac]" — fingerDy > 0 scrolls up.
/// Prefix with "swipe " for horizontal 2-finger back/forward swipe: "swipe <fingerDx> <fingerFrames> <momDx0> <decay> [xFrac yFrac]"
/// (fingerDx > 0 = swipe right / Back; fingerDx < 0 = swipe left / Forward).
enum DebugTrackpadReplay {
    private static var activeTimer: Timer?

    static func run(spec: String, in window: NSWindow) {
        activeTimer?.invalidate()
        activeTimer = nil
        let trimmed = spec.trimmingCharacters(in: .whitespacesAndNewlines)
        let isHorizontal = trimmed.hasPrefix("swipe ")
        let numStr = isHorizontal ? String(trimmed.dropFirst(6)) : trimmed
        let p = numStr.split(separator: " ").compactMap { Double($0) }
        let fingerD = p.count > 0 ? p[0] : 40
        let fingerFrames = p.count > 1 ? Int(p[1]) : 8
        let mom0 = p.count > 2 ? p[2] : 60
        let decay = p.count > 3 ? p[3] : 0.955
        let xf = p.count > 4 ? p[4] : 0.5
        let yf = p.count > 5 ? p[5] : 0.5
        // Optional 7th value: milliseconds between events (default 120 Hz), to mimic a slow finger.
        let interval = p.count > 6 ? max(1, p[6]) / 1000.0 : 1.0 / 120.0

        // (delta, scrollPhase, momentumPhase) in CGEvent field values.
        var steps: [(Double, Int64, Int64)] = [(0, 128, 0), (fingerD, 1, 0)]
        for _ in 0..<max(0, fingerFrames - 1) { steps.append((fingerD, 2, 0)) }
        steps.append((0, 4, 0))
        if mom0 != 0 {
            var d = mom0
            steps.append((d, 0, 1))
            while abs(d) >= 0.5 { d *= decay; steps.append((d, 0, 2)) }
            steps.append((0, 0, 3))
        }

        let frame = window.frame
        let screenH = NSScreen.screens.first?.frame.height ?? frame.maxY
        let pt = CGPoint(x: frame.minX + frame.width * xf, y: screenH - (frame.minY + frame.height * (1 - yf)))
        var i = 0
        let timer = Timer(timeInterval: interval, repeats: true) { t in
            guard i < steps.count else {
                t.invalidate()
                if activeTimer === t { activeTimer = nil }
                return
            }
            let (delta, ph, mo) = steps[i]; i += 1
            let w1: Int32 = isHorizontal ? 0 : Int32(delta.rounded())
            let w2: Int32 = isHorizontal ? Int32(delta.rounded()) : 0
            guard let e = CGEvent(scrollWheelEvent2Source: nil, units: .pixel, wheelCount: isHorizontal ? 2 : 1,
                                  wheel1: w1, wheel2: w2, wheel3: 0) else { return }
            e.location = pt
            e.setIntegerValueField(.scrollWheelEventIsContinuous, value: 1)
            if isHorizontal {
                e.setDoubleValueField(.scrollWheelEventFixedPtDeltaAxis2, value: delta / 10.0)
                e.setIntegerValueField(.scrollWheelEventPointDeltaAxis2, value: Int64(delta.rounded()))
            } else {
                e.setDoubleValueField(.scrollWheelEventFixedPtDeltaAxis1, value: delta / 10.0)
                e.setIntegerValueField(.scrollWheelEventPointDeltaAxis1, value: Int64(delta.rounded()))
            }
            e.setIntegerValueField(.scrollWheelEventScrollPhase, value: ph)
            e.setIntegerValueField(.scrollWheelEventMomentumPhase, value: mo)
            e.timestamp = CGEventTimestamp(ProcessInfo.processInfo.systemUptime * 1e9)
            SyntheticEventTargeting.target(e, window: window,
                                           pointInWindow: NSPoint(x: frame.width * xf, y: frame.height * (1 - yf)))
            if let ev = NSEvent(cgEvent: e) {
                NSApp.postEvent(ev, atStart: false)
            }
        }
        ScrollDebugLog.write("replay \(spec) steps=\(steps.count) at \(pt) win=\(window.windowNumber)")
        SwipeDebugLog.write("replay \(spec) steps=\(steps.count) win=\(window.windowNumber)")
        activeTimer = timer
        RunLoop.main.add(timer, forMode: .common)
    }

    /// Debug-only Look Up driver (see SafariumDebugLookUp in AppDelegate).
    static func lookUp(spec: String, in window: NSWindow, webTab: (() -> SXBrowserTab?)? = nil) {
        guard let content = window.contentView, let cls = NSClassFromString("RenderWidgetHostViewCocoa") else { return }
        func widgets(_ view: NSView) -> [NSView] {
            (view.isKind(of: cls) && !view.isHiddenOrHasHiddenAncestor ? [view] : []) + view.subviews.flatMap(widgets)
        }
        guard let widget = widgets(content).first else { return }
        // The dictionary panel only appears for the active app's key window.
        NSApp.activate()
        window.makeKeyAndOrderFront(nil)
        window.makeFirstResponder(widget)
        let parts = spec.split(separator: " ")
        if parts.first == "point", parts.count == 3, let x = Double(parts[1]), let y = Double(parts[2]),
           let event = NSEvent.mouseEvent(with: .leftMouseDown, location: NSPoint(x: x, y: content.bounds.height - y),
                                          modifierFlags: [], timestamp: ProcessInfo.processInfo.systemUptime,
                                          windowNumber: window.windowNumber, context: nil, eventNumber: 0,
                                          clickCount: 1, pressure: 1) {
            widget.quickLook(with: event)
            return
        }
        // "force x y": a force click at x y with a simulated pressure ramp, through the real controller setup.
        if parts.first == "force", parts.count == 3, let x = Double(parts[1]), let y = Double(parts[2]),
           let tab = webTab?() {
            tab.debugForceClick(atViewPoint: widget.convert(NSPoint(x: x, y: content.bounds.height - y), from: nil), inWidget: widget)
            return
        }
        // "link x y url": the system Look Up panel for a link, as a force click on it shows it.
        if parts.first == "link", parts.count == 4, let x = Double(parts[1]), let y = Double(parts[2]),
           let url = URL(string: String(parts[3])) {
            let v = widget.convert(NSPoint(x: x, y: content.bounds.height - y), from: nil)
            SXBrowserTab.debugShowLinkLookUp(for: url, rect: NSRect(x: v.x - 30, y: v.y - 8, width: 60, height: 16), in: widget)
            return
        }
        if parts.first == "plain", parts.count == 3, let x = Double(parts[1]), let y = Double(parts[2]) {
            content.showDefinition(for: NSAttributedString(string: "browser"), at: NSPoint(x: x, y: content.bounds.height - y))
            return
        }
    }

    /// Replays a trackpad pinch ("<totalMagnification> <seconds> [holdSec] [xf] [yf]") through the app's event queue at
    /// 120 Hz, so the magnify monitor and the Tab Overview pinch see it like a real one. Logs to stderr.
    static func pinch(spec: String, in window: NSWindow) {
        activeTimer?.invalidate()
        activeTimer = nil
        let p = spec.split(separator: " ").compactMap { Double($0) }
        let total = p.count > 0 ? p[0] : -1.2
        let dur = p.count > 1 ? p[1] : 0.45
        let hold = p.count > 2 ? p[2] : 0
        let xf = p.count > 3 ? p[3] : 0.5
        let yf = p.count > 4 ? p[4] : 0.5
        let n = max(2, Int(dur * 120))
        var steps: [(Double, Int64)] = [(0, 1)]
        for i in 0..<n {
            let t = (Double(i) + 0.5) / Double(n)
            steps.append((total / Double(n) * 1.5 * (1 - pow(2 * t - 1, 2)), 2))
        }
        for _ in 0..<Int(hold * 120) { steps.append((0, 2)) }
        steps.append((0, 4))
        let frame = window.frame
        let screenH = NSScreen.screens.first?.frame.height ?? frame.maxY
        let pt = CGPoint(x: frame.minX + frame.width * xf, y: screenH - (frame.minY + frame.height * (1 - yf)))
        var i = 0
        var reported = false
        let timer = Timer(timeInterval: 1.0 / 120.0, repeats: true) { t in
            guard i < steps.count else {
                t.invalidate()
                if activeTimer === t { activeTimer = nil }
                return
            }
            let (mag, phase) = steps[i]; i += 1
            guard let e = CGEvent(source: nil) else { return }
            e.type = CGEventType(rawValue: 29)!                                  // gesture; AppKit maps HID zoom to .magnify
            e.location = pt
            e.setIntegerValueField(CGEventField(rawValue: 110)!, value: 8)       // gesture HID type: zoom
            e.setDoubleValueField(CGEventField(rawValue: 113)!, value: mag)      // magnification
            e.setIntegerValueField(CGEventField(rawValue: 132)!, value: phase)   // 1 began, 2 changed, 4 ended
            e.timestamp = CGEventTimestamp(ProcessInfo.processInfo.systemUptime * 1e9)
            SyntheticEventTargeting.target(e, window: window,
                                           pointInWindow: NSPoint(x: frame.width * xf, y: frame.height * (1 - yf)))
            guard let ev = NSEvent(cgEvent: e) else { return }
            if !reported {
                reported = true
                fputs("[pinch-replay] type=\(ev.type.rawValue) mag=\(ev.type == .magnify ? ev.magnification : -99) phase=\(ev.type == .magnify ? ev.phase.rawValue : 0)\n", stderr)
            }
            // Posted gesture events skip local monitors; dispatch directly (monitors run inside sendEvent).
            NSApp.sendEvent(ev)
        }
        activeTimer = timer
        RunLoop.main.add(timer, forMode: .common)
    }
}
