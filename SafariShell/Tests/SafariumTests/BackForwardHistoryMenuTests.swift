import XCTest
import AppKit
@testable import Safarium

@MainActor
final class BackForwardHistoryMenuTests: HermeticTestCase {
    private var controllers: [SafariWindowController] = []

    override func setUp() {
        super.setUp()
        MainActor.assumeIsolated { _ = NSApplication.shared }
    }

    override func tearDown() {
        MainActor.assumeIsolated {
            controllers.forEach { $0.window?.close() }
            controllers.removeAll()
        }
        super.tearDown()
    }

    private func makeController() -> SafariWindowController {
        let engine = MockBrowserEngine()
        let wc = SafariWindowController(engine: engine, isPrivate: false)
        wc.openURLInActiveOrNewTab(URL(string: "safarium://start")!, newTab: true)
        controllers.append(wc)
        return wc
    }

    private func activeMockTab(of wc: SafariWindowController) -> MockBrowserTab? {
        guard let tabs = uiPrivate(wc, "tabs", as: [BrowserTabEngine].self),
              let idx = uiPrivate(wc, "activeTabIndex", as: Int.self),
              tabs.indices.contains(idx) else { return nil }
        return tabs[idx] as? MockBrowserTab
    }

    func testMockTabBackAndForwardEntriesAndMultiStepJump() {
        let tab = MockBrowserTab()
        tab.simulatedLoadDelay = 0
        tab.loadURL(URL(string: "safarium://start")!)

        XCTAssertTrue(tab.backHistoryEntries().isEmpty)
        XCTAssertTrue(tab.forwardHistoryEntries().isEmpty)

        tab.loadURL(URL(string: "https://www.apple.com")!)
        tab.loadURL(URL(string: "https://github.com")!)
        tab.loadURL(URL(string: "https://en.wikipedia.org")!)

        let back = tab.backHistoryEntries()
        XCTAssertEqual(back.count, 3)
        XCTAssertEqual(back[0].url?.absoluteString, "https://github.com")
        XCTAssertEqual(back[1].url?.absoluteString, "https://www.apple.com")
        XCTAssertEqual(back[2].title, "Start Page")
        XCTAssertNil(back[2].url)
        XCTAssertTrue(tab.forwardHistoryEntries().isEmpty)

        // Multi-step jump straight back to Start Page
        tab.navigateToHistoryEntry(back[2])
        XCTAssertEqual(tab.currentURL?.absoluteString, "safarium://start")
        XCTAssertTrue(tab.backHistoryEntries().isEmpty)

        let forward = tab.forwardHistoryEntries()
        XCTAssertEqual(forward.count, 3)
        XCTAssertEqual(forward[0].url?.absoluteString, "https://www.apple.com")
        XCTAssertEqual(forward[1].url?.absoluteString, "https://github.com")
        XCTAssertEqual(forward[2].url?.absoluteString, "https://en.wikipedia.org")

        // Multi-step jump forward straight to GitHub
        tab.navigateToHistoryEntry(forward[1])
        XCTAssertEqual(tab.currentURL?.absoluteString, "https://github.com")
        XCTAssertEqual(tab.backHistoryEntries().map { $0.url?.absoluteString ?? $0.title }, ["https://www.apple.com", "Start Page"])
        XCTAssertEqual(tab.forwardHistoryEntries().map { $0.url?.absoluteString ?? $0.title }, ["https://en.wikipedia.org"])
    }

    func testWindowControllerBackMenuMatchesStartPageAndCustomizeLayout() {
        let wc = makeController()
        guard let tab = activeMockTab(of: wc) else {
            return XCTFail("Expected MockBrowserTab")
        }
        tab.simulatedLoadDelay = 0
        XCTAssertNil(wc.buildBackForwardHistoryMenu(direction: .back))
        XCTAssertNil(wc.buildBackForwardHistoryMenu(direction: .forward))

        // Start Page -> Apple (matches single-entry Start Page menu)
        tab.loadURL(URL(string: "https://www.apple.com")!)
        guard let backMenu = wc.buildBackForwardHistoryMenu(direction: .back) else {
            return XCTFail("Expected Back history menu after navigating from Start Page")
        }
        XCTAssertEqual(backMenu.items.count, 3)
        XCTAssertEqual(backMenu.items[0].title, "Start Page")
        XCTAssertNil(backMenu.items[0].image)
        XCTAssertTrue(backMenu.items[1].isSeparatorItem)
        XCTAssertEqual(backMenu.items[2].title, "Customize Toolbar…")
        XCTAssertNotNil(backMenu.items[2].image)
        XCTAssertNil(wc.buildBackForwardHistoryMenu(direction: .forward))

        // Activate "Start Page" menu item directly
        let startItem = backMenu.items[0]
        _ = startItem.target?.perform(startItem.action, with: startItem)
        XCTAssertEqual(tab.currentURL?.absoluteString, "safarium://start")

        // Now Forward menu has Apple + Option-alternate URL + separator + Customize Toolbar…
        guard let fwdMenu = wc.buildBackForwardHistoryMenu(direction: .forward) else {
            return XCTFail("Expected Forward history menu after returning to Start Page")
        }
        XCTAssertEqual(fwdMenu.items.count, 4)
        XCTAssertEqual(fwdMenu.items[0].title, MockPagePreset.preset(for: URL(string: "https://www.apple.com")!).title)
        XCTAssertFalse(fwdMenu.items[0].isAlternate)
        XCTAssertTrue(fwdMenu.items[1].isAlternate)
        XCTAssertEqual(fwdMenu.items[1].keyEquivalentModifierMask, [.option])
        XCTAssertEqual(fwdMenu.items[1].title, "https://www.apple.com")
        XCTAssertTrue(fwdMenu.items[2].isSeparatorItem)
        XCTAssertEqual(fwdMenu.items[3].title, "Customize Toolbar…")
    }

    func testWindowControllerMultiPageMenuJumpBackAndForward() {
        let wc = makeController()
        guard let tab = activeMockTab(of: wc) else {
            return XCTFail("Expected MockBrowserTab")
        }
        tab.simulatedLoadDelay = 0
        tab.loadURL(URL(string: "https://www.apple.com")!)
        tab.loadURL(URL(string: "https://github.com")!)
        tab.loadURL(URL(string: "https://en.wikipedia.org")!)

        guard let backMenu = wc.buildBackForwardHistoryMenu(direction: .back) else {
            return XCTFail("Expected Back history menu")
        }
        let nonAlternateHistoryItems = backMenu.items.filter { !$0.isAlternate && !$0.isSeparatorItem && $0.title != "Customize Toolbar…" }
        XCTAssertEqual(nonAlternateHistoryItems.count, 3)
        XCTAssertEqual(nonAlternateHistoryItems[2].title, "Start Page")

        // Click Apple (index 1 in non-alternate history items)
        let appleItem = nonAlternateHistoryItems[1]
        _ = appleItem.target?.perform(appleItem.action, with: appleItem)
        XCTAssertEqual(tab.currentURL?.absoluteString, "https://www.apple.com")

        // Forward menu now has GitHub then Wikipedia
        guard let fwdMenu = wc.buildBackForwardHistoryMenu(direction: .forward) else {
            return XCTFail("Expected Forward history menu")
        }
        let fwdNonAlt = fwdMenu.items.filter { !$0.isAlternate && !$0.isSeparatorItem && $0.title != "Customize Toolbar…" }
        XCTAssertEqual(fwdNonAlt.count, 2)

        // Click Wikipedia (index 1)
        let wikiItem = fwdNonAlt[1]
        _ = wikiItem.target?.perform(wikiItem.action, with: wikiItem)
        XCTAssertEqual(tab.currentURL?.absoluteString, "https://en.wikipedia.org")
    }

    func testGlassActionCapsuleWiresLongPressMenuProviderAndPressedHighlight() {
        let menu = NSMenu(title: "Back")
        menu.addItem(NSMenuItem(title: "Start Page", action: nil, keyEquivalent: ""))

        let capsule = GlassActionCapsule(specs: [
            .init(
                id: "back",
                symbolName: "chevron.backward",
                tooltip: "Back",
                width: 36,
                onClick: {},
                longPressMenuProvider: { menu }
            )
        ], horizontalPadding: 0, fullSlotHover: true)

        guard let btn = capsule.button(for: "back") as? HoverableToolbarGlyphButton else {
            return XCTFail("Expected HoverableToolbarGlyphButton")
        }
        XCTAssertNotNil(btn.longPressMenuProvider)
        XCTAssertTrue(btn.longPressMenuProvider?() === menu)
        XCTAssertFalse(btn.mouseDownCanMoveWindow)

        btn.isEnabled = false
        XCTAssertTrue(btn.mouseDownCanMoveWindow)
        btn.isEnabled = true

        btn.pressedBackgroundColor = NSColor.black.withAlphaComponent(0.11)
        btn.setPressedHighlight(true)
        let circle = uiPrivate(btn, "hoverCircleLayer", as: CALayer.self)
        XCTAssertEqual(circle?.backgroundColor, btn.pressedBackgroundColor.cgColor)

        btn.setPressedHighlight(false)
        XCTAssertEqual(circle?.backgroundColor, NSColor.clear.cgColor)
    }

    func testQuickClickFiresActionWithoutInvokingLongPressMenu() throws {
        var clickCount = 0
        var menuRequests = 0
        let capsule = GlassActionCapsule(specs: [
            .init(
                id: "back",
                symbolName: "chevron.backward",
                tooltip: "Back",
                width: 36,
                onClick: { clickCount += 1 },
                longPressMenuProvider: {
                    menuRequests += 1
                    return nil
                }
            )
        ], horizontalPadding: 0, fullSlotHover: true)

        let win = uiHostWindow(size: NSSize(width: 200, height: 80))
        defer { win.close() }
        let root = NSView(frame: NSRect(x: 0, y: 0, width: 200, height: 80))
        win.contentView = root
        root.addSubview(capsule)
        capsule.frame = NSRect(x: 20, y: 20, width: 36, height: SafariMetrics.glassButtonSize)
        capsule.layoutSubtreeIfNeeded()

        let btn = try XCTUnwrap(capsule.button(for: "back") as? HoverableToolbarGlyphButton)
        btn.longPressDelay = 0.25

        let centerInWin = btn.convert(NSPoint(x: btn.bounds.midX, y: btn.bounds.midY), to: nil)
        let down = try XCTUnwrap(NSEvent.mouseEvent(
            with: .leftMouseDown,
            location: centerInWin,
            modifierFlags: [],
            timestamp: ProcessInfo.processInfo.systemUptime,
            windowNumber: win.windowNumber,
            context: nil,
            eventNumber: 1,
            clickCount: 1,
            pressure: 1.0
        ))
        let up = try XCTUnwrap(NSEvent.mouseEvent(
            with: .leftMouseUp,
            location: centerInWin,
            modifierFlags: [],
            timestamp: ProcessInfo.processInfo.systemUptime + 0.01,
            windowNumber: win.windowNumber,
            context: nil,
            eventNumber: 2,
            clickCount: 1,
            pressure: 0.0
        ))
        win.postEvent(up, atStart: false)
        btn.mouseDown(with: down)

        XCTAssertEqual(clickCount, 1)
        XCTAssertEqual(menuRequests, 0)
    }

    func testLongPressOpensMenuAndSuppressesSingleClick() throws {
        var clickCount = 0
        var menuRequests = 0
        let menu = NSMenu(title: "Back")
        menu.addItem(NSMenuItem(title: "Start Page", action: nil, keyEquivalent: ""))

        let capsule = GlassActionCapsule(specs: [
            .init(
                id: "back",
                symbolName: "chevron.backward",
                tooltip: "Back",
                width: 36,
                onClick: { clickCount += 1 },
                longPressMenuProvider: {
                    menuRequests += 1
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) {
                        menu.cancelTracking()
                    }
                    return menu
                }
            )
        ], horizontalPadding: 0, fullSlotHover: true)

        let win = uiHostWindow(size: NSSize(width: 200, height: 80))
        defer { win.close() }
        let root = NSView(frame: NSRect(x: 0, y: 0, width: 200, height: 80))
        win.contentView = root
        root.addSubview(capsule)
        capsule.frame = NSRect(x: 20, y: 20, width: 36, height: SafariMetrics.glassButtonSize)
        capsule.layoutSubtreeIfNeeded()

        let btn = try XCTUnwrap(capsule.button(for: "back") as? HoverableToolbarGlyphButton)
        btn.longPressDelay = 0.08

        let centerInWin = btn.convert(NSPoint(x: btn.bounds.midX, y: btn.bounds.midY), to: nil)
        let down = try XCTUnwrap(NSEvent.mouseEvent(
            with: .leftMouseDown,
            location: centerInWin,
            modifierFlags: [],
            timestamp: ProcessInfo.processInfo.systemUptime,
            windowNumber: win.windowNumber,
            context: nil,
            eventNumber: 3,
            clickCount: 1,
            pressure: 1.0
        ))
        btn.mouseDown(with: down)

        XCTAssertEqual(menuRequests, 1)
        XCTAssertEqual(clickCount, 0)
        let circle = uiPrivate(btn, "hoverCircleLayer", as: CALayer.self)
        XCTAssertEqual(circle?.backgroundColor, NSColor.clear.cgColor)
    }
}
