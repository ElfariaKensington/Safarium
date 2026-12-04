import XCTest
import AppKit
@testable import Safarium

/// Verifies that tab-scoped extension action badges (e.g. uBlock Origin Lite, Bitwarden) stay strictly
/// isolated to the window whose active tab owns that badge, while global/default badges (without a tabId)
/// continue to appear across all windows.
@MainActor
final class MultiWindowBadgeIsolationTests: HermeticTestCase {

    /// Spy engine that stores global and per-tab extension badges and resolves `installedExtensions(for:)`
    /// per tab, matching `SXExtensionManager`'s isolation semantics.
    private final class BadgeSpyEngine: BrowserEngine {
        let engineName = "BadgeSpy"
        let isRealChromium = false
        var onExtensionsDidUpdate: (([BrowserExtensionItem]) -> Void)?

        struct BaseExtension {
            let id: String
            let name: String
            let allowInPrivate: Bool
        }

        private(set) var baseExtensions: [BaseExtension]
        private var globalBadges: [String: (text: String, color: NSColor?)] = [:]
        private var tabBadges: [String: [String: (text: String, color: NSColor?)]] = [:]
        private(set) var foregroundTab: BrowserTabEngine?

        init(extensions: [BaseExtension]) {
            self.baseExtensions = extensions
        }

        func start() throws {}
        func shutdown() {}

        func createTab(initialURL: URL?, parentView: NSView?, isPrivate: Bool) -> BrowserTabEngine {
            let tab = T8SpyTab()
            if let initialURL {
                tab.loadURL(initialURL)
            }
            return tab
        }

        func setForegroundTab(_ tab: BrowserTabEngine?) {
            foregroundTab = tab
        }

        func setGlobalBadge(extID: String, text: String?, color: NSColor? = nil) {
            if let text, !text.isEmpty {
                globalBadges[extID] = (text, color)
            } else {
                globalBadges.removeValue(forKey: extID)
            }
            notifyUpdated()
        }

        func setTabBadge(extID: String, tabID: String, text: String?, color: NSColor? = nil) {
            var perExt = tabBadges[extID] ?? [:]
            if let text, !text.isEmpty {
                perExt[tabID] = (text, color)
            } else {
                perExt.removeValue(forKey: tabID)
            }
            tabBadges[extID] = perExt
            notifyUpdated()
        }

        func notifyUpdated() {
            onExtensionsDidUpdate?(installedExtensions())
            NotificationCenter.default.post(name: .safariumExtensionsDidUpdate, object: self)
        }

        func installedExtensions() -> [BrowserExtensionItem] {
            installedExtensions(for: foregroundTab)
        }

        func installedExtensions(for tab: BrowserTabEngine?) -> [BrowserExtensionItem] {
            let isWebTab = (tab != nil) && (tab?.isNativeInternalPage == false) && (tab?.currentURL != nil)
            let tabID = isWebTab ? tab?.tabID : nil

            return baseExtensions.map { base in
                let resolved: (text: String, color: NSColor?)?
                if let tabID, let tabBadge = tabBadges[base.id]?[tabID] {
                    resolved = tabBadge
                } else if let global = globalBadges[base.id] {
                    resolved = global
                } else {
                    resolved = nil
                }
                return BrowserExtensionItem(
                    id: base.id,
                    name: base.name,
                    version: "1.0",
                    icon: nil,
                    badgeText: resolved?.text,
                    badgeColor: resolved?.color,
                    popupURL: nil,
                    enabled: true,
                    allowInPrivate: base.allowInPrivate
                )
            }
        }
    }

    private var savedDefaults: [String: Any] = [:]
    private var madeWindows: [SafariWindowController] = []

    override func setUp() {
        super.setUp()
        MainActor.assumeIsolated {
            _ = NSApplication.shared
            savedDefaults = UIDefaultsSandbox.snapshot()
            UIDefaultsSandbox.clear()
        }
    }

    override func tearDown() {
        MainActor.assumeIsolated {
            for wc in madeWindows {
                wc.window?.close()
            }
            madeWindows.removeAll()
            UIDefaultsSandbox.restore(savedDefaults)
        }
        super.tearDown()
    }

    private func makeWindow(engine: BadgeSpyEngine, isPrivate: Bool = false) -> SafariWindowController {
        let wc = SafariWindowController(engine: engine, isPrivate: isPrivate)
        wc.window?.contentView?.layoutSubtreeIfNeeded()
        madeWindows.append(wc)
        return wc
    }

    private func badgeText(for extID: String, in wc: SafariWindowController) -> String? {
        wc.renderedToolbarExtensions.first(where: { $0.id == extID })?.badgeText
    }

    private func drainCoalescedRefresh(until condition: (() -> Bool)? = nil, timeout: TimeInterval = 1.5) {
        let deadline = Date(timeIntervalSinceNow: timeout)
        if let condition {
            while !condition() && Date() < deadline {
                RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.02))
            }
        }
        // Always give any other window's coalesced 150ms refresh a full settle window to catch leaks.
        RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.22))
    }

    func testPerTabBadgeInWindowADoesNotLeakToWindowB() {
        let ublockID = "ublock-lite-ext-id"
        let bitwardenID = "bitwarden-ext-id"
        let engine = BadgeSpyEngine(extensions: [
            .init(id: ublockID, name: "uBlock Origin Lite", allowInPrivate: true),
            .init(id: bitwardenID, name: "Bitwarden", allowInPrivate: true),
        ])

        let winA = makeWindow(engine: engine)
        let tabA = winA.createNewTab(url: URL(string: "https://www.youtube.com/watch?v=123")!, activate: true)

        // Opening Window B AFTER Window A previously overwrote engine.onExtensionsDidUpdate,
        // causing Window A's badge updates to be delivered onto Window B's toolbar.
        let winB = makeWindow(engine: engine)
        let tabB = winB.createNewTab(url: URL(string: "https://example.com/")!, activate: true)

        // Window A's active tab gets uBlock="5" and Bitwarden="1"; Window B's active tab has none.
        engine.setForegroundTab(tabA)
        engine.setTabBadge(extID: ublockID, tabID: tabA.tabID, text: "5", color: .systemRed)
        engine.setTabBadge(extID: bitwardenID, tabID: tabA.tabID, text: "1", color: .systemBlue)
        drainCoalescedRefresh { self.badgeText(for: ublockID, in: winA) == "5" && self.badgeText(for: bitwardenID, in: winA) == "1" }

        XCTAssertEqual(badgeText(for: ublockID, in: winA), "5", "Window A should show its active tab's uBlock badge")
        XCTAssertEqual(badgeText(for: bitwardenID, in: winA), "1", "Window A should show its active tab's Bitwarden badge")
        XCTAssertNil(badgeText(for: ublockID, in: winB), "Window A's uBlock badge must NOT leak onto Window B")
        XCTAssertNil(badgeText(for: bitwardenID, in: winB), "Window A's Bitwarden badge must NOT leak onto Window B")

        // Now Window B sets its own distinct badge on tabB; Window A must keep its own badges unchanged.
        engine.setTabBadge(extID: ublockID, tabID: tabB.tabID, text: "2", color: .systemRed)
        drainCoalescedRefresh { self.badgeText(for: ublockID, in: winB) == "2" }

        XCTAssertEqual(badgeText(for: ublockID, in: winA), "5")
        XCTAssertEqual(badgeText(for: bitwardenID, in: winA), "1")
        XCTAssertEqual(badgeText(for: ublockID, in: winB), "2")
        XCTAssertNil(badgeText(for: bitwardenID, in: winB))

        // Rapid increment on Window A's tab still updates Window A without leaking to Window B.
        engine.setTabBadge(extID: ublockID, tabID: tabA.tabID, text: "12", color: .systemRed)
        drainCoalescedRefresh { self.badgeText(for: ublockID, in: winA) == "12" }

        XCTAssertEqual(badgeText(for: ublockID, in: winA), "12")
        XCTAssertEqual(badgeText(for: ublockID, in: winB), "2")
    }

    func testGlobalBadgeShowsInAllWindowsWhilePerTabOverrideStaysIsolated() {
        let extID = "global-and-tab-ext-id"
        let engine = BadgeSpyEngine(extensions: [
            .init(id: extID, name: "MultiBadgeExt", allowInPrivate: true),
        ])

        let winA = makeWindow(engine: engine)
        let tabA = winA.createNewTab(url: URL(string: "https://github.com/")!, activate: true)

        let winB = makeWindow(engine: engine)
        _ = winB.createNewTab(url: URL(string: "https://apple.com/")!, activate: true)

        // Global badge (no tabId) appears in both windows.
        engine.setGlobalBadge(extID: extID, text: "!", color: .systemOrange)
        drainCoalescedRefresh { self.badgeText(for: extID, in: winA) == "!" && self.badgeText(for: extID, in: winB) == "!" }

        XCTAssertEqual(badgeText(for: extID, in: winA), "!")
        XCTAssertEqual(badgeText(for: extID, in: winB), "!")

        // Per-tab override on Window A's tab replaces the badge ONLY in Window A; Window B keeps "!".
        engine.setTabBadge(extID: extID, tabID: tabA.tabID, text: "9", color: .systemRed)
        drainCoalescedRefresh { self.badgeText(for: extID, in: winA) == "9" }

        XCTAssertEqual(badgeText(for: extID, in: winA), "9")
        XCTAssertEqual(badgeText(for: extID, in: winB), "!")

        // Clearing Window A's per-tab override restores the global badge in Window A.
        engine.setTabBadge(extID: extID, tabID: tabA.tabID, text: nil)
        drainCoalescedRefresh { self.badgeText(for: extID, in: winA) == "!" }

        XCTAssertEqual(badgeText(for: extID, in: winA), "!")
        XCTAssertEqual(badgeText(for: extID, in: winB), "!")
    }

    func testSwitchingTabsInWindowAUpdatesOnlyWindowA() {
        let ublockID = "ublock-switch-ext-id"
        let engine = BadgeSpyEngine(extensions: [
            .init(id: ublockID, name: "uBlock Origin Lite", allowInPrivate: true),
        ])

        let winA = makeWindow(engine: engine)
        let tabA1 = winA.createNewTab(url: URL(string: "https://news.ycombinator.com/")!, activate: true)
        let tabA2 = winA.createNewTab(url: URL(string: "https://docs.swift.org/")!, activate: false)

        let winB = makeWindow(engine: engine)
        let tabB1 = winB.createNewTab(url: URL(string: "https://webkit.org/")!, activate: true)

        engine.setTabBadge(extID: ublockID, tabID: tabA1.tabID, text: "7")
        engine.setTabBadge(extID: ublockID, tabID: tabB1.tabID, text: "3")
        drainCoalescedRefresh {
            self.badgeText(for: ublockID, in: winA) == "7" && self.badgeText(for: ublockID, in: winB) == "3"
        }

        XCTAssertEqual(badgeText(for: ublockID, in: winA), "7")
        XCTAssertEqual(badgeText(for: ublockID, in: winB), "3")

        // Switch Window A to tabA2 (which has no badge): Window A clears to nil, Window B keeps "3".
        winA.selectTab(at: 1)
        _ = tabA2
        drainCoalescedRefresh {
            self.badgeText(for: ublockID, in: winA) == nil && self.badgeText(for: ublockID, in: winB) == "3"
        }

        XCTAssertNil(badgeText(for: ublockID, in: winA))
        XCTAssertEqual(badgeText(for: ublockID, in: winB), "3")

        // Switch Window A back to tabA1: Window A restores "7", Window B still has "3".
        winA.selectTab(at: 0)
        drainCoalescedRefresh {
            self.badgeText(for: ublockID, in: winA) == "7" && self.badgeText(for: ublockID, in: winB) == "3"
        }

        XCTAssertEqual(badgeText(for: ublockID, in: winA), "7")
        XCTAssertEqual(badgeText(for: ublockID, in: winB), "3")
    }
}
