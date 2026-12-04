import XCTest
import AppKit
@testable import Safarium

/// Toolbar items slide when they reorder, a drag placeholder opens or moves, or an item is added or removed, and new
/// items pop in. The windows are ordered in far off screen so the motion guards (visible window) pass.
@MainActor
final class ToolbarMotionTests: HermeticTestCase {
    private var hosts: [NSWindow] = []

    override func setUp() {
        super.setUp()
        MainActor.assumeIsolated { _ = NSApplication.shared }
    }

    override func tearDown() {
        MainActor.assumeIsolated {
            hosts.forEach { $0.close() }
            hosts.removeAll()
        }
        super.tearDown()
    }

    private func visibleHost(_ view: NSView, width: CGFloat) {
        let w = uiHostWindow(size: NSSize(width: max(width, 400), height: 80))
        w.setFrameOrigin(NSPoint(x: -20000, y: -20000))
        w.orderFront(nil)
        hosts.append(w)
        let root = NSView(frame: NSRect(x: 0, y: 0, width: max(width, 400), height: 80))
        root.wantsLayer = true
        w.contentView = root
        root.addSubview(view)
        view.frame = NSRect(x: 0, y: 0, width: width, height: SafariMetrics.glassButtonSize)
        view.layoutSubtreeIfNeeded()
    }

    private func shift(_ view: NSView?) -> CGFloat? {
        guard let a = view?.layer?.animation(forKey: "sxReorderShift") as? CABasicAnimation,
              let v = a.fromValue as? NSValue else { return nil }
        return v.pointValue.x
    }

    private func spec(_ id: String) -> GlassActionCapsule.ActionSpec {
        GlassActionCapsule.ActionSpec(id: id, symbolName: "circle", tooltip: id, width: 36, onClick: {})
    }

    func testNativeReorderSlidesMovedButtons() throws {
        try XCTSkipIf(MotionPreference.reduced)
        let cap = GlassActionCapsule(specs: [spec("a"), spec("b"), spec("c")])
        visibleHost(cap, width: 114)
        cap.applyNativeButtonOrder(["c", "a", "b"], animated: true)
        // c jumped two slots left, so it starts 72 pt to the right of where it now sits; a and b start 36 pt left.
        XCTAssertEqual(shift(cap.button(for: "c")) ?? 0, 72, accuracy: 0.5)
        XCTAssertEqual(shift(cap.button(for: "a")) ?? 0, -36, accuracy: 0.5)
        XCTAssertEqual(shift(cap.button(for: "b")) ?? 0, -36, accuracy: 0.5)
    }

    func testNativeReorderWithoutAnimationAddsNoMotion() {
        let cap = GlassActionCapsule(specs: [spec("a"), spec("b")])
        visibleHost(cap, width: 78)
        cap.applyNativeButtonOrder(["b", "a"], animated: false)
        XCTAssertNil(shift(cap.button(for: "a")))
        XCTAssertNil(shift(cap.button(for: "b")))
    }

    func testDragPlaceholderOpeningSlidesNeighbours() throws {
        try XCTSkipIf(MotionPreference.reduced)
        let cap = GlassActionCapsule(specs: [spec("a"), spec("b")])
        visibleHost(cap, width: 78)
        cap.setPlaceholderVisibleIndex(0, animated: true)
        XCTAssertNotNil(shift(cap.button(for: "a")))
        XCTAssertNotNil(shift(cap.button(for: "b")))
        XCTAssertLessThan(shift(cap.button(for: "a")) ?? 0, 0)  // pushed right: starts left of its new spot
    }

    func testStandaloneExtensionAddPopsInAndKeepsExistingIcons() throws {
        try XCTSkipIf(MotionPreference.reduced)
        let cap = ExtensionsToolbarCapsuleView(zone: .trailing)
        cap.translatesAutoresizingMaskIntoConstraints = true
        visibleHost(cap, width: 140)
        cap.update(extensions: [uiExtension("a"), uiExtension("b")])
        let a = cap.anchorButton(forExtensionID: "a")
        cap.update(extensions: [uiExtension("n"), uiExtension("a"), uiExtension("b")], animated: true)
        XCTAssertTrue(cap.anchorButton(forExtensionID: "a") === a, "kept icon is reused, not rebuilt")
        XCTAssertNotNil(cap.anchorButton(forExtensionID: "n")?.layer?.animation(forKey: "sxItemPopIn"))
        XCTAssertEqual(cap.anchorButton(forExtensionID: "a")?.frame.minX ?? 0, cap.slotFrame(forIndex: 1).minX, accuracy: 0.5)
    }

    func testStandaloneExtensionRemoveFadesOut() throws {
        try XCTSkipIf(MotionPreference.reduced)
        let cap = ExtensionsToolbarCapsuleView(zone: .trailing)
        cap.translatesAutoresizingMaskIntoConstraints = true
        visibleHost(cap, width: 140)
        cap.update(extensions: [uiExtension("a"), uiExtension("b")])
        let a = cap.anchorButton(forExtensionID: "a")
        cap.update(extensions: [uiExtension("b")], animated: true)
        XCTAssertNil(cap.anchorButton(forExtensionID: "a"))
        XCTAssertNotNil(a?.superview, "removed icon stays while it fades")
        XCTAssertEqual(cap.anchorButton(forExtensionID: "b")?.frame.minX ?? 0, cap.slotFrame(forIndex: 0).minX, accuracy: 0.5)
    }

    /// A gap opened for a native button has the button's width, and a drop into it lands at the gap's native slot.
    func testNativeGapHasButtonWidthAndReportsNativeSlot() {
        let cap = GlassActionCapsule(specs: [spec("a"), spec("b"), spec("c")])
        visibleHost(cap, width: 114)
        cap.setHidden(true, for: "b", animated: false)
        let before = cap.currentRequiredWidth
        cap.setPlaceholderVisibleIndex(1, animated: false, width: cap.specWidth(for: "b"))
        XCTAssertEqual(cap.currentRequiredWidth - before, 36, accuracy: 0.5)
        XCTAssertEqual(cap.placeholderVisibleIndex, 1)
        XCTAssertEqual(cap.nativeIndexAtPlaceholder, 1)
        cap.setPlaceholderVisibleIndex(nil, animated: false)
        XCTAssertNil(cap.placeholderVisibleIndex)
        XCTAssertEqual(cap.currentRequiredWidth, before, accuracy: 0.5)
    }
}
