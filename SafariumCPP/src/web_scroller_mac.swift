import AppKit

@_cdecl("SafariumIsSmoothedWheel")
public func isSmoothedWheel() -> Bool {
    // LinearMouse marks its generated wheel events with "SMOOTH". They
    // otherwise carry the same precise deltas and phases as trackpad input.
    guard let event = NSApp?.currentEvent, event.type == .scrollWheel else { return false }
    return event.cgEvent?.getIntegerValueField(.eventSourceUserData) == 0x534D_4F4F_5448
}

@_cdecl("SafariumWheelPoints")
public func wheelPoints(_ x: UnsafeMutablePointer<Float>, _ y: UnsafeMutablePointer<Float>) {
    guard let event = NSApp?.currentEvent, event.type == .scrollWheel,
          !event.hasPreciseScrollingDeltas, let cg = event.cgEvent else { return }
    // Keep faster system acceleration without replacing a full line with
    // a smaller pixel delta. AppKit owns axis remapping and direction.
    let vertical = abs(Float(cg.getIntegerValueField(.scrollWheelEventPointDeltaAxis1)))
    let horizontal = abs(Float(cg.getIntegerValueField(.scrollWheelEventPointDeltaAxis2)))
    let dx = horizontal == 0 && event.modifierFlags.contains(.shift) ? vertical : horizontal
    if x.pointee != 0 && dx > abs(x.pointee) { x.pointee = x.pointee.sign == .minus ? -dx : dx }
    if y.pointee != 0 && vertical > abs(y.pointee) { y.pointee = y.pointee.sign == .minus ? -vertical : vertical }
}

private final class ScrollerEntry {
    let view = WebViewportScrollerView(frame: .zero)
    var tabID: UInt64 = 0
}

private var scrollers: [UnsafeMutableRawPointer: ScrollerEntry] = [:]

@_cdecl("SafariumRemoveWebScroller")
public func removeWebScroller(_ owner: UnsafeMutableRawPointer) {
    guard let entry = scrollers.removeValue(forKey: owner) else { return }
    entry.view.onScrollToY = nil
    entry.view.hideImmediately()
    entry.view.removeFromSuperview()
}

@_cdecl("SafariumUpdateWebScroller")
public func updateWebScroller(_ owner: UnsafeMutableRawPointer, _ windowNumber: Int, _ tabID: UInt64,
                              _ right: Double, _ top: Double, _ bottom: Double, _ scrollY: Double,
                              _ contentHeight: Double, _ viewportHeight: Double, _ topInset: Double,
                              _ pageScale: Double, _ overscroll: Double, _ dark: Bool, _ eligible: Bool,
                              _ scrollToY: @escaping @convention(c) (UnsafeMutableRawPointer, UInt64, Double) -> Void) {
    guard eligible, let window = NSApp.window(withWindowNumber: windowNumber), let host = window.contentView,
          bottom > top else {
        scrollers[owner]?.view.setPageEligible(false)
        return
    }
    let entry: ScrollerEntry
    if let existing = scrollers[owner] { entry = existing }
    else {
        entry = ScrollerEntry()
        scrollers[owner] = entry
    }
    let view = entry.view
    if view.superview !== host {
        view.removeFromSuperview()
        host.addSubview(view, positioned: .above, relativeTo: nil)
    }
    let bounds = host.bounds
    let height = bottom - top
    let frame = NSRect(x: bounds.minX + right - WebViewportScrollerView.stripWidth,
                       y: host.isFlipped ? bounds.minY + top : bounds.maxY - bottom,
                       width: WebViewportScrollerView.stripWidth, height: height)
    if view.frame != frame { view.frame = frame }
    let changedTab = entry.tabID != tabID
    if changedTab {
        entry.tabID = tabID
        view.setPageEligible(false)
        view.onScrollToY = { y in scrollToY(owner, tabID, Double(y)) }
    }
    view.setSurfaceDark(dark)
    view.updateMetrics(scrollY: scrollY, contentHeight: contentHeight, viewportHeight: viewportHeight,
                       topObscuredInset: topInset, pageScale: pageScale, flashIfChanged: !changedTab)
    view.setPageEligible(true)
    view.updateOverscrollY(overscroll)
}
