import XCTest
import AppKit
import ObjectiveC
@testable import Safarium

/// Address-bar popover: suggestion building, selection math, popover mode, row layout, relative dates, monogram and artwork rects.
@MainActor
final class AddressBarPopoverTests: HermeticTestCase {
    typealias Ctl = AddressBarPopoverController
    private var controller: Ctl!
    private var savedFavorites: [AssetLoader.BookmarkEntry] = []

    private let suggestionsKey = "Safarium.Pref.SearchSuggestions"
    private let favoritesOrderKey = "Safarium.FavoritesOrderURLs.v1"
    private let customFavoritesKey = "Safarium.CustomFavoritesEntries.v1"

    override func setUp() {
        super.setUp()
        MainActor.assumeIsolated { self.setUpIsolated() }
    }

    private func setUpIsolated() {
        _ = NSApplication.shared
        savedFavorites = AssetLoader.shared.favorites()
        AssetLoader.shared.saveFavoritesOrder([])
        AssetLoader.shared.clearHistory()
        UserDefaults.standard.removeObject(forKey: suggestionsKey)
        controller = Ctl()
    }

    override func tearDown() {
        MainActor.assumeIsolated { self.tearDownIsolated() }
        super.tearDown()
    }

    private func tearDownIsolated() {
        controller.close()
        controller = nil
        AssetLoader.shared.saveFavoritesOrder(savedFavorites)
        UserDefaults.standard.removeObject(forKey: favoritesOrderKey)
        UserDefaults.standard.removeObject(forKey: customFavoritesKey)
        AssetLoader.shared.clearHistory()
        UserDefaults.standard.removeObject(forKey: suggestionsKey)
    }

    // MARK: helpers

    private func bookmark(_ id: String, _ title: String, _ url: String) -> AssetLoader.BookmarkEntry {
        AssetLoader.BookmarkEntry(id: id, title: title, url: url, color: nil)
    }

    private func tab(_ id: String, _ title: String, _ url: String, active: Bool = false, start: Bool = false) -> Ctl.OpenTabInfo {
        Ctl.OpenTabInfo(id: id, title: title, url: URL(string: url)!, favicon: nil, isActive: active, isStartPage: start)
    }

    private func group(_ domain: String, _ url: String, title: String = "", visited: Date = Date(), count: Int = 1) -> Ctl.RecentGroup {
        Ctl.RecentGroup(domain: domain, latestURL: URL(string: url)!, title: title, count: count, visitedAt: visited, favicon: nil)
    }

    /// Sets the controller's query and context without showing the panel.
    private func setState(query: String, isPrivate: Bool = false, recent: [Ctl.RecentGroup] = [], tabs: [Ctl.OpenTabInfo] = [], activeDomain: String = "") {
        controller.update(query: query, isDark: false, isPrivate: isPrivate, recentGroups: recent, openTabs: tabs, activeDomain: activeDomain)
    }

    private func build(_ query: String, isPrivate: Bool = false, recent: [Ctl.RecentGroup] = [], tabs: [Ctl.OpenTabInfo] = []) -> [Ctl.SuggestionItem] {
        setState(query: query, isPrivate: isPrivate, recent: recent, tabs: tabs)
        controller.buildQuerySuggestions(query: query)
        return controller.suggestions
    }

    private func styles(_ items: [Ctl.SuggestionItem]) -> [Ctl.SuggestionRowStyle] {
        items.map(\.style)
    }

    private func urlOf(_ item: Ctl.SuggestionItem) -> URL? {
        if case .url(let u) = item.kind { return u }
        return nil
    }

    private func searchOf(_ item: Ctl.SuggestionItem) -> String? {
        if case .search(let q) = item.kind { return q }
        return nil
    }

    private func tabIDOf(_ item: Ctl.SuggestionItem) -> String? {
        if case .switchToTab(let id) = item.kind { return id }
        return nil
    }

    private func setSearchSuggestions(_ on: Bool) {
        UserDefaults.standard.set(on, forKey: suggestionsKey)
    }

    private func engineKey(query: String) -> String {
        "\(BrowserSettings.shared.effectiveSearchEngine(isPrivate: false).rawValue)::\(query)"
    }

    private func seedHistory(_ entries: [(title: String, url: String)]) {
        // recordHistoryVisit inserts at the front, so record oldest first to keep the given order (newest first).
        for e in entries.reversed() {
            AssetLoader.shared.recordHistoryVisit(url: URL(string: e.url)!, title: e.title, visitedAt: Date())
        }
    }

    // MARK: - Value models

    func testRecentGroupStoresAllFields() {
        let now = Date(timeIntervalSince1970: 1_000)
        let g = Ctl.RecentGroup(domain: "a.com", latestURL: URL(string: "https://a.com/x")!, title: "A", count: 3, visitedAt: now, favicon: nil)
        XCTAssertEqual(g.domain, "a.com")
        XCTAssertEqual(g.latestURL.absoluteString, "https://a.com/x")
        XCTAssertEqual(g.title, "A")
        XCTAssertEqual(g.count, 3)
        XCTAssertEqual(g.visitedAt, now)
        XCTAssertNil(g.favicon)
    }

    func testOpenTabInfoStoresStartPageAndActiveFlags() {
        let t = tab("t9", "Start", "safarium://start", active: true, start: true)
        XCTAssertEqual(t.id, "t9")
        XCTAssertTrue(t.isActive)
        XCTAssertTrue(t.isStartPage)
        XCTAssertEqual(t.url.scheme, "safarium")
    }

    func testReadingListEntryStoresFields() {
        let e = Ctl.ReadingListEntry(title: "WebKit", domain: "webkit.org", url: URL(string: "https://webkit.org/")!)
        XCTAssertEqual(e.title, "WebKit")
        XCTAssertEqual(e.domain, "webkit.org")
        XCTAssertEqual(e.url.host, "webkit.org")
    }

    func testSuggestionItemKeepsKindAndStyle() {
        let item = Ctl.SuggestionItem(title: "T", subtitle: "S", iconURLString: "", prefetchedIcon: nil,
                                      symbolName: "globe", style: .topHit, kind: .url(URL(string: "https://x.io")!))
        XCTAssertEqual(item.title, "T")
        XCTAssertEqual(item.subtitle, "S")
        XCTAssertEqual(item.symbolName, "globe")
        XCTAssertEqual(item.style, .topHit)
        XCTAssertEqual(urlOf(item)?.host, "x.io")
    }

    func testSuggestionKindCasesCarryPayloads() {
        XCTAssertEqual(searchOf(Ctl.SuggestionItem(title: "", subtitle: "", iconURLString: "", prefetchedIcon: nil, symbolName: nil, style: .googleSuggestion, kind: .search("q"))), "q")
        XCTAssertEqual(tabIDOf(Ctl.SuggestionItem(title: "", subtitle: "", iconURLString: "", prefetchedIcon: nil, symbolName: nil, style: .switchToTab, kind: .switchToTab("tab-7"))), "tab-7")
    }

    func testSuggestionRowStylesAreDistinct() {
        let all: [Ctl.SuggestionRowStyle] = [.topHit, .switchToTab, .googleSuggestion, .bookmarkOrHistory]
        for (i, a) in all.enumerated() {
            for (j, b) in all.enumerated() where i != j {
                XCTAssertNotEqual(String(describing: a), String(describing: b))
            }
        }
    }

    // MARK: - Controller state

    func testNewControllerIsNotShown() {
        XCTAssertFalse(controller.isShown)
    }

    func testCommitWithoutShownPanelReturnsFalse() {
        XCTAssertFalse(controller.commitSelectedSuggestionIfAny())
    }

    func testMoveSelectionWhenNotShownIsNoOp() {
        controller.moveSelection(delta: 1)
        controller.moveSelection(delta: -1)
        XCTAssertFalse(controller.isShown)
        XCTAssertTrue(controller.suggestions.isEmpty)
    }

    func testRepositionWhenNotShownIsNoOp() {
        controller.repositionIfShown()
        XCTAssertFalse(controller.isShown)
    }

    func testUpdateWithoutPanelStoresSuggestionsOnlyOnBuild() {
        setState(query: "abc")
        XCTAssertTrue(controller.suggestions.isEmpty)
        controller.buildQuerySuggestions(query: "abc")
        XCTAssertEqual(controller.suggestions.count, 1)
    }

    // MARK: - Selection wraparound (nextSelectionIndex)

    func testSelectionFromNoneForwardStartsAtFirst() {
        XCTAssertEqual(Ctl.nextSelectionIndex(current: -1, delta: 1, count: 5), 0)
    }

    func testSelectionFromNoneBackwardStartsAtLast() {
        XCTAssertEqual(Ctl.nextSelectionIndex(current: -1, delta: -1, count: 5), 4)
    }

    func testSelectionFromNoneWithZeroDeltaStartsAtLast() {
        XCTAssertEqual(Ctl.nextSelectionIndex(current: -1, delta: 0, count: 5), 4)
    }

    func testSelectionForwardSteps() {
        XCTAssertEqual(Ctl.nextSelectionIndex(current: 0, delta: 1, count: 5), 1)
        XCTAssertEqual(Ctl.nextSelectionIndex(current: 3, delta: 1, count: 5), 4)
    }

    func testSelectionForwardWrapsFromLast() {
        XCTAssertEqual(Ctl.nextSelectionIndex(current: 4, delta: 1, count: 5), 0)
    }

    func testSelectionBackwardWrapsFromFirst() {
        XCTAssertEqual(Ctl.nextSelectionIndex(current: 0, delta: -1, count: 5), 4)
    }

    func testSelectionBackwardSteps() {
        XCTAssertEqual(Ctl.nextSelectionIndex(current: 3, delta: -2, count: 5), 1)
    }

    func testSelectionDeltaEqualToCountWrapsToSameIndex() {
        XCTAssertEqual(Ctl.nextSelectionIndex(current: 2, delta: 5, count: 5), 2)
        XCTAssertEqual(Ctl.nextSelectionIndex(current: 2, delta: -5, count: 5), 2)
    }

    func testSelectionDeltaLargerThanCountWraps() {
        XCTAssertEqual(Ctl.nextSelectionIndex(current: 0, delta: 7, count: 5), 2)
        XCTAssertEqual(Ctl.nextSelectionIndex(current: 1, delta: 12, count: 5), 3)
    }

    func testSelectionSingleItemAlwaysZero() {
        XCTAssertEqual(Ctl.nextSelectionIndex(current: 0, delta: 1, count: 1), 0)
        XCTAssertEqual(Ctl.nextSelectionIndex(current: 0, delta: -1, count: 1), 0)
        XCTAssertEqual(Ctl.nextSelectionIndex(current: -1, delta: 1, count: 1), 0)
    }

    func testSelectionEmptyListReturnsNil() {
        XCTAssertNil(Ctl.nextSelectionIndex(current: -1, delta: 1, count: 0))
        XCTAssertNil(Ctl.nextSelectionIndex(current: 0, delta: 1, count: 0))
    }

    func testSelectionNegativeDeltaLargerThanCountStaysInRange() {
        // Regression target: a backward move larger than the list must still land on a valid row.
        XCTAssertEqual(Ctl.nextSelectionIndex(current: 1, delta: -5, count: 3), 2)
    
    }

    func testSelectionResultAlwaysInRangeForForwardDeltas() {
        for count in 1...9 {
            for current in 0..<count {
                for delta in 0...20 {
                    let r = Ctl.nextSelectionIndex(current: current, delta: delta, count: count)
                    XCTAssertNotNil(r)
                    XCTAssertTrue((0..<count).contains(r ?? -1), "current \(current) delta \(delta) count \(count)")
                }
            }
        }
    }

    // MARK: - Popover width

    func testPopoverWidthWithoutHostUsesDefaultWidthCap() {
        XCTAssertEqual(Ctl.popoverWidth(hostWindowWidth: nil), 576)
        XCTAssertEqual(Ctl.popoverWidth(hostWindowWidth: nil, standaloneLayout: true), 652)
    }

    func testPopoverWidthCapsAtSafariMeasuredWidth() {
        XCTAssertEqual(Ctl.popoverWidth(hostWindowWidth: 1000), 576)
        XCTAssertEqual(Ctl.popoverWidth(hostWindowWidth: 600), 576)
        XCTAssertEqual(Ctl.popoverWidth(hostWindowWidth: 1200, standaloneLayout: true), 652)
    }

    func testPopoverWidthShrinksWithNarrowHostButNotBelowFourEighty() {
        XCTAssertEqual(Ctl.popoverWidth(hostWindowWidth: 560), 536)
        XCTAssertEqual(Ctl.popoverWidth(hostWindowWidth: 504), 480)
        XCTAssertEqual(Ctl.popoverWidth(hostWindowWidth: 300), 480)
        XCTAssertEqual(Ctl.popoverWidth(hostWindowWidth: 0), 480)
        XCTAssertEqual(Ctl.popoverWidth(hostWindowWidth: -100), 480)
    }

    func testPopoverWidthBoundaryAtFiveOhFiveAndSixHundred() {
        XCTAssertEqual(Ctl.popoverWidth(hostWindowWidth: 505), 481)
        XCTAssertEqual(Ctl.popoverWidth(hostWindowWidth: 599), 575)
        XCTAssertEqual(Ctl.popoverWidth(hostWindowWidth: 600), 576)
    }

    // MARK: - Start popover mode (blank / URL query)

    func testStartModeForBlankQueries() {
        for q in ["", "   ", "\n\t", " \u{00A0}"] {
            setState(query: q)
            XCTAssertTrue(controller.isStartPopoverMode(), "query '\(q)'")
        }
    }

    func testStartModeForHTTPAndHTTPSPrefixes() {
        for q in ["http://", "https://x.com", "  https://x  ", "http://example.com/path?q=1"] {
            setState(query: q)
            XCTAssertTrue(controller.isStartPopoverMode(), "query '\(q)'")
        }
    }

    func testStartModeAcceptsUppercaseSchemes() {
        for q in ["HTTP://EXAMPLE.COM", "HTTPS://A.B", "Https://mixed.case"] {
            setState(query: q)
            XCTAssertTrue(controller.isStartPopoverMode(), "query '\(q)'")
        }
    }

    func testSearchModeForPlainWords() {
        for q in ["swift", "example.com", "hello world", "http", "https", "httpx://a", "ftp://x", "http:", "www.apple.com"] {
            setState(query: q)
            XCTAssertFalse(controller.isStartPopoverMode(), "query '\(q)'")
        }
    }

    func testSearchModeForFullwidthSchemeIsNotAURL() {
        setState(query: "ｈｔｔｐ://x")
        XCTAssertFalse(controller.isStartPopoverMode())
    }

    func testStartModeChangesWhenQueryUpdates() {
        setState(query: "swift")
        XCTAssertFalse(controller.isStartPopoverMode())
        setState(query: "https://swift.org")
        XCTAssertTrue(controller.isStartPopoverMode())
        setState(query: "")
        XCTAssertTrue(controller.isStartPopoverMode())
    }

    // MARK: - Recently viewed filtering

    func testRecentlyViewedKeepsOnlyHTTPAndHTTPS() {
        setState(query: "", recent: [
            group("a.com", "https://a.com/"),
            group("b.com", "http://b.com/"),
            group("c.com", "ftp://c.com/"),
            group("d", "safarium://start"),
            group("e", "file:///tmp/x.html"),
        ])
        let out = controller.filteredRecentlyViewedGroups().map(\.domain)
        XCTAssertEqual(out, ["a.com", "b.com"])
    }

    func testRecentlyViewedDropsAboutBlankTitlesCaseInsensitively() {
        setState(query: "", recent: [
            group("a.com", "https://a.com/", title: "about:blank"),
            group("b.com", "https://b.com/", title: "About:Blank"),
            group("c.com", "https://c.com/", title: "Real"),
        ])
        XCTAssertEqual(controller.filteredRecentlyViewedGroups().map(\.domain), ["c.com"])
    }

    func testRecentlyViewedExcludesActiveDomainCaseInsensitively() {
        setState(query: "", recent: [group("a.com", "https://a.com/"), group("b.com", "https://b.com/")], activeDomain: "A.COM")
        XCTAssertEqual(controller.filteredRecentlyViewedGroups().map(\.domain), ["b.com"])
    }

    func testRecentlyViewedFallsBackWhenEveryGroupIsActiveDomain() {
        setState(query: "", recent: [group("a.com", "https://a.com/")], activeDomain: "a.com")
        XCTAssertEqual(controller.filteredRecentlyViewedGroups().map(\.domain), ["a.com"])
    }

    func testRecentlyViewedEmptyActiveDomainKeepsAll() {
        setState(query: "", recent: [group("a.com", "https://a.com/"), group("b.com", "https://b.com/")], activeDomain: "")
        XCTAssertEqual(controller.filteredRecentlyViewedGroups().count, 2)
    }

    func testRecentlyViewedUnknownActiveDomainKeepsAll() {
        setState(query: "", recent: [group("a.com", "https://a.com/")], activeDomain: "zzz.io")
        XCTAssertEqual(controller.filteredRecentlyViewedGroups().map(\.domain), ["a.com"])
    }

    func testRecentlyViewedEmptyInputGivesEmpty() {
        setState(query: "", recent: [])
        XCTAssertTrue(controller.filteredRecentlyViewedGroups().isEmpty)
    }

    func testRecentlyViewedAllInvalidGivesEmpty() {
        setState(query: "", recent: [group("x", "ftp://x/"), group("y", "about:blank")])
        XCTAssertTrue(controller.filteredRecentlyViewedGroups().isEmpty)
    }

    // MARK: - URL keys for de-duplication

    func testURLKeyDropsSchemeAndWWWAndLowercasesHost() {
        XCTAssertEqual(controller.normalizedURLKey(URL(string: "https://WWW.Example.COM/Path/")!), "example.com/path")
    }

    func testURLKeyForRootPathsIsSameWithOrWithoutSlash() {
        XCTAssertEqual(controller.normalizedURLKey(URL(string: "https://example.com")!), "example.com/")
        XCTAssertEqual(controller.normalizedURLKey(URL(string: "https://example.com/")!), "example.com/")
    }

    func testURLKeyStripsWWWOnlyOnce() {
        XCTAssertEqual(controller.normalizedURLKey(URL(string: "https://www.www.example.com/")!), "www.example.com/")
    }

    func testURLKeyKeepsSubdomainWWWInside() {
        XCTAssertEqual(controller.normalizedURLKey(URL(string: "https://sub.www.example.com/")!), "sub.www.example.com/")
    }

    func testURLKeyDoesNotStripWWWWithoutDot() {
        XCTAssertEqual(controller.normalizedURLKey(URL(string: "https://wwwexample.com/")!), "wwwexample.com/")
    }

    func testURLKeyTrimsSlashesAroundPathAndKeepsCase() {
        XCTAssertEqual(controller.normalizedURLKey(URL(string: "https://example.com//A/B//")!), "example.com/a/b")
    }

    func testURLKeySchemeAndWWWIgnoredForSamePath() {
        // Same host and path → same key; this is the intended dedupe for identical pages.
        XCTAssertEqual(controller.normalizedURLKey(URL(string: "https://example.com/a")!),
                       controller.normalizedURLKey(URL(string: "http://www.example.com/a")!))
    }

    func testURLKeysForDifferentQueriesMustDiffer() {
        XCTAssertNotEqual(controller.normalizedURLKey(URL(string: "https://example.com/item?id=1")!),
                          controller.normalizedURLKey(URL(string: "https://example.com/item?id=2")!))
    
    }

    func testURLKeysForDifferentPortsMustDiffer() {
        XCTAssertNotEqual(controller.normalizedURLKey(URL(string: "https://example.com:8443/")!),
                          controller.normalizedURLKey(URL(string: "https://example.com/")!))
    
    }

    // MARK: - Query suggestions: top hit

    func testEmptyStateProducesOnlySearchRow() {
        let items = build("xyz")
        XCTAssertEqual(styles(items), [.googleSuggestion])
        XCTAssertEqual(items[0].title, "xyz")
        XCTAssertEqual(items[0].symbolName, "magnifyingglass")
        XCTAssertEqual(searchOf(items[0]), "xyz")
    }

    func testTopHitFromOpenTabByDomainPrefix() {
        let items = build("app", tabs: [tab("t1", "Shop", "https://www.apple.com/shop")])
        XCTAssertEqual(items.first?.style, .topHit)
        XCTAssertEqual(items.first?.title, "apple.com")
        XCTAssertEqual(urlOf(items[0])?.absoluteString, "https://www.apple.com/shop")
    }

    func testTopHitFromOpenTabByTitlePrefixShowsDisplayURL() {
        let items = build("apple", tabs: [tab("t1", "Apple Store", "https://example.org/x")])
        XCTAssertEqual(items.first?.style, .topHit)
        XCTAssertEqual(items.first?.title, "example.org")
        XCTAssertEqual(items.first?.subtitle, "example.org/x")
    }

    func testStartPageTabIsNeverTopHit() {
        let items = build("app", tabs: [tab("s", "App Start", "safarium://start", start: true)])
        XCTAssertFalse(items.contains { $0.style == .topHit })
    }

    func testActiveTabCanBeTopHit() {
        let items = build("gith", tabs: [tab("a", "GitHub", "https://github.com/", active: true)])
        XCTAssertEqual(items.first?.style, .topHit)
        XCTAssertEqual(urlOf(items[0])?.host, "github.com")
    }

    func testOpenTabBeatsFavoriteAsTopHit() {
        AssetLoader.shared.saveFavoritesOrder([bookmark("f1", "Apple", "https://www.apple.com/")])
        let items = build("app", tabs: [tab("t1", "Apple Tab", "https://apple.example/tab")])
        XCTAssertEqual(urlOf(items[0])?.absoluteString, "https://apple.example/tab")
    }

    func testFavoriteTopHitShowsFavoriteTitleAsSubtitle() {
        AssetLoader.shared.saveFavoritesOrder([bookmark("f1", "Apple Store", "https://www.apple.com/")])
        let items = build("app")
        XCTAssertEqual(items.first?.style, .topHit)
        XCTAssertEqual(items.first?.title, "apple.com")
        XCTAssertEqual(items.first?.subtitle, "Apple Store")
        XCTAssertEqual(urlOf(items[0])?.absoluteString, "https://www.apple.com/")
    }

    func testFavoriteTopHitSubtitleIsDomainWhenTitleMatchesDomain() {
        AssetLoader.shared.saveFavoritesOrder([bookmark("f1", "APPLE.COM", "https://www.apple.com/")])
        let items = build("app")
        XCTAssertEqual(items.first?.subtitle, "apple.com")
    }

    func testFavoriteWithMalformedURLIsSkipped() {
        AssetLoader.shared.saveFavoritesOrder([bookmark("f1", "Bad", "http://[bad")])
        let items = build("bad")
        XCTAssertEqual(styles(items), [.googleSuggestion])
    }

    func testRecentGroupTopHitWithEmptyTitleUsesDisplayURLAsSubtitle() {
        let items = build("git", recent: [group("github.com", "https://github.com/repo")])
        XCTAssertEqual(items.first?.style, .topHit)
        XCTAssertEqual(items.first?.title, "github.com")
        XCTAssertEqual(items.first?.subtitle, "github.com/repo")
    }

    func testRecentGroupTopHitUsesTitleAsSubtitleWhenPresent() {
        let items = build("swift", recent: [group("forums.swift.org", "https://forums.swift.org/", title: "Swift Forums")])
        XCTAssertEqual(items.first?.style, .topHit)
        XCTAssertEqual(items.first?.subtitle, "Swift Forums")
    }

    func testTypedDomainBecomesTopHitWithGlobeSymbol() {
        let items = build("example.org/path")
        XCTAssertEqual(items.first?.style, .topHit)
        XCTAssertEqual(items.first?.symbolName, "globe")
        XCTAssertEqual(urlOf(items[0])?.absoluteString, "https://example.org/path")
        XCTAssertEqual(items.first?.title, "example.org")
    }

    func testTypedTextWithSpaceIsNotDomainTopHit() {
        let items = build("my site.com")
        XCTAssertEqual(styles(items), [.googleSuggestion])
    }

    func testTypedTextWithoutDotIsNotDomainTopHit() {
        let items = build("localhost")
        XCTAssertEqual(styles(items), [.googleSuggestion])
    }

    func testUppercaseHTTPSQueryTopHitIsNormalizedAsURL() {
        let items = build("HTTPS://EXAMPLE.COM")
        XCTAssertEqual(items.first?.style, .topHit)
        XCTAssertEqual(urlOf(items.first ?? items[0])?.host?.lowercased(), "example.com")
    
    }

    func testUnicodeTitlePrefixMatchesCaseInsensitively() {
        let items = build("ÜNÏ", tabs: [tab("t1", "Ünïcode Page", "https://unicode.example/")])
        XCTAssertEqual(items.first?.style, .topHit)
        XCTAssertEqual(items.first?.title, "unicode.example")
    }

    func testEmojiTitlePrefixMatches() {
        let items = build("🍎", tabs: [tab("t1", "🍎 Apple", "https://apple.example/")])
        XCTAssertEqual(items.first?.style, .topHit)
    }

    // MARK: - Query suggestions: switch to tab

    func testSwitchToTabRowsForMatchingInactiveTabs() {
        let items = build("gi", tabs: [
            tab("a", "Git Book", "https://git-scm.com/book", active: true),
            tab("b", "Git Docs", "https://git-scm.com/docs"),
        ])
        let switchRows = items.filter { $0.style == .switchToTab }
        XCTAssertEqual(switchRows.map { tabIDOf($0) }, ["b"])
        XCTAssertEqual(switchRows.first?.subtitle, "git-scm.com • Opened Tab")
    }

    func testSwitchToTabCapsAtThree() {
        let tabs = (1...5).map { tab("t\($0)", "Git \($0)", "https://git\($0).example/") }
        let items = build("git", tabs: tabs)
        let ids = items.filter { $0.style == .switchToTab }.compactMap { tabIDOf($0) }
        XCTAssertEqual(ids, ["t1", "t2", "t3"])
    }

    func testSwitchToTabSkipsStartPages() {
        let items = build("start", tabs: [tab("s", "Start Page", "safarium://start", start: true)])
        XCTAssertFalse(items.contains { $0.style == .switchToTab })
    }

    func testSwitchToTabTitleFallsBackToDomainWhenBlank() {
        let items = build("blank", tabs: [tab("t", "   ", "https://blank.example/x")])
        let row = items.first { $0.style == .switchToTab }
        XCTAssertEqual(row?.title, "blank.example")
    }

    func testSwitchToTabMatchesOnURLText() {
        let items = build("docs", tabs: [tab("t", "Reference", "https://docs.example/")])
        XCTAssertTrue(items.contains { $0.style == .switchToTab && tabIDOf($0) == "t" })
    }

    func testSwitchToTabMatchesOnDomain() {
        let items = build("parser", tabs: [tab("t", "Notes", "https://parser.example/")])
        XCTAssertTrue(items.contains { $0.style == .switchToTab })
    }

    func testSwitchRowsFollowTopHitAndPrecedeSearch() {
        let items = build("gi", tabs: [tab("a", "Git A", "https://a.example/"), tab("b", "Git B", "https://b.example/")])
        XCTAssertEqual(styles(items).first, .topHit)
        XCTAssertEqual(styles(items).last, .googleSuggestion)
    }

    // MARK: - Query suggestions: live Google cache

    func testLiveSuggestionsAppendedAfterTypedQuery() {
        setSearchSuggestions(true)
        controller.googleSuggestCache[engineKey(query: "xy")] = ["xyz", "xyzzy"]
        let items = build("xy")
        let search = items.filter { $0.style == .googleSuggestion }.map(\.title)
        XCTAssertEqual(search, ["xy", "xyz", "xyzzy"])
    }

    func testLiveSuggestionsAreDeduplicatedAndTrimmed() {
        setSearchSuggestions(true)
        controller.googleSuggestCache[engineKey(query: "xy")] = ["xyz", "XYZ", "  ", "XY", "xy   ", "xyzzy", "xyz "]
        let items = build("xy")
        let search = items.filter { $0.style == .googleSuggestion }.map(\.title)
        XCTAssertEqual(search, ["xy", "xyz", "xyzzy"])
    }

    func testLiveSuggestionsCappedAtFive() {
        setSearchSuggestions(true)
        controller.googleSuggestCache[engineKey(query: "q")] = (1...8).map { "q\($0)" }
        let items = build("q")
        let search = items.filter { $0.style == .googleSuggestion }
        XCTAssertEqual(search.count, 6)
        XCTAssertEqual(search.last?.title, "q5")
    }

    func testLiveSuggestionsIgnoredWhenSuggestionsDisabled() {
        setSearchSuggestions(false)
        controller.googleSuggestCache[engineKey(query: "xy")] = ["xyz"]
        let items = build("xy")
        XCTAssertEqual(styles(items), [.googleSuggestion])
    }

    func testLiveSuggestionsIgnoredInPrivateMode() {
        setSearchSuggestions(true)
        controller.googleSuggestCache[engineKey(query: "xy")] = ["xyz"]
        let items = build("xy", isPrivate: true)
        XCTAssertEqual(items.filter { $0.style == .googleSuggestion }.count, 1)
    }

    func testLiveSuggestionCacheMissLeavesOnlyTypedQuery() {
        setSearchSuggestions(true)
        let items = build("nothing-cached")
        XCTAssertEqual(styles(items), [.googleSuggestion])
    }

    func testTypedQueryRowIsFirstSearchRowAndCarriesOriginalCase() {
        let items = build("MixedCase")
        XCTAssertEqual(searchOf(items[0]), "MixedCase")
    }

    // MARK: - Query suggestions: bookmarks and history

    func testFavoriteMatchingTitleAppearsAsBookmarkRow() {
        AssetLoader.shared.saveFavoritesOrder([bookmark("f1", "Zebra Guide", "https://zoo.example/z")])
        let items = build("zebra")
        XCTAssertTrue(items.contains { $0.style == .topHit && $0.title == "zoo.example" })
    }

    func testDuplicateOfTopHitIsNotRepeatedInBookmarks() {
        AssetLoader.shared.saveFavoritesOrder([
            bookmark("f1", "Apple", "https://www.apple.com/"),
            bookmark("f2", "Apple Dev", "https://developer.apple.com/"),
        ])
        let items = build("apple")
        let bookmarkRows = items.filter { $0.style == .bookmarkOrHistory }
        XCTAssertEqual(bookmarkRows.count, 1)
        XCTAssertEqual(urlOf(bookmarkRows[0])?.host, "developer.apple.com")
    }

    func testHistoryTitleAndDomainDuplicateIsSkipped() {
        seedHistory([(title: "Docs", url: "https://a.example/x"), (title: "Docs", url: "https://a.example/y")])
        let items = build("docs")
        XCTAssertEqual(items.filter { $0.style == .bookmarkOrHistory }.count, 1)
    }

    func testBookmarkHistoryRowsCappedAtFour() {
        seedHistory((1...6).map { (title: "News \($0)", url: "https://news\($0).example/") })
        let items = build("news")
        XCTAssertEqual(items.filter { $0.style == .bookmarkOrHistory }.count, 4)
    }

    func testBookmarkHistoryRowUsesDomainWhenTitleBlank() {
        seedHistory([(title: "Blank Top", url: "https://blank.example/"), (title: "   ", url: "https://page-blank.example/page")])
        let items = build("blank")
        let row = items.first { $0.style == .bookmarkOrHistory }
        XCTAssertEqual(row?.title, "page-blank.example")
        XCTAssertEqual(row?.subtitle, "page-blank.example/page")
    }

    func testHistoryMatchesOnURLText() {
        seedHistory([(title: "Unrelated", url: "https://match-by-url.example/")])
        let items = build("by-url")
        XCTAssertTrue(items.contains { $0.style == .bookmarkOrHistory })
    }

    func testRecentGroupMatchesBookmarkRowWhenNotTopHit() {
        let recents = [
            group("alpha.example", "https://alpha.example/a", title: "Zed"),
            group("beta.example", "https://beta.example/b", title: "Beta Zed"),
        ]
        let items = build("zed", recent: recents)
        XCTAssertEqual(items.first?.style, .topHit)
        XCTAssertEqual(items.filter { $0.style == .bookmarkOrHistory }.map(\.title), ["Beta Zed"])
    }

    func testBookmarkRowsKeepHistoryOrder() {
        seedHistory([(title: "Gamma news", url: "https://g.example/"), (title: "Beta news", url: "https://b.example/")])
        let items = build("news")
        XCTAssertEqual(items.filter { $0.style == .bookmarkOrHistory }.map(\.title), ["Gamma news", "Beta news"])
    }

    func testPrivateModeHidesHistoryRows() {
        seedHistory([(title: "Secret Journal", url: "https://journal.example/")])
        let items = build("journal", isPrivate: true)
        XCTAssertFalse(items.contains { urlOf($0)?.host == "journal.example" })
    
    }

    func testPrivateModeKeepsBookmarkRows() {
        AssetLoader.shared.saveFavoritesOrder([bookmark("f1", "Private Fav", "https://fav.example/")])
        let items = build("private", isPrivate: true)
        XCTAssertTrue(items.contains { urlOf($0)?.host == "fav.example" })
    }

    func testHistoryTitleMatchAddsSingleRow() {
        AssetLoader.shared.recordHistoryVisit(url: URL(string: "https://ok.example/")!, title: "Broken Candidate")
        let items = build("candidate")
        XCTAssertEqual(items.filter { $0.style == .bookmarkOrHistory }.count, 1)
    }

    // MARK: - Suggestion row ordering and totals

    func testRowOrderIsTopHitSwitchSearchThenBookmarks() {
        seedHistory([(title: "Fox News", url: "https://fox.example/"), (title: "Fox Archive", url: "https://fox-archive.example/")])
        let items = build("fox", tabs: [
            tab("a", "Fox A", "https://a.example/"),
            tab("b", "Fox B", "https://b.example/"),
        ])
        XCTAssertEqual(styles(items), [.topHit, .switchToTab, .switchToTab, .googleSuggestion, .bookmarkOrHistory])
    }

    func testSuggestionsReplacedOnEachBuild() {
        _ = build("one", tabs: [tab("t", "One", "https://one.example/")])
        let second = build("two")
        XCTAssertEqual(styles(second), [.googleSuggestion])
    }

    // MARK: - Relative day labels

    private let now = Date(timeIntervalSince1970: 1_000_000)

    private func label(secondsAgo: TimeInterval) -> String {
        Ctl.formatRelativeDay(now.addingTimeInterval(-secondsAgo), now: now)
    }

    func testRelativeDayJustNowForSameMoment() {
        XCTAssertEqual(label(secondsAgo: 0), "Just now")
    }

    func testRelativeDayJustNowJustBelowOneHour() {
        XCTAssertEqual(label(secondsAgo: 3599), "Just now")
    }

    func testRelativeDayTodayAtExactlyOneHour() {
        XCTAssertEqual(label(secondsAgo: 3600), "Today")
    }

    func testRelativeDayTodayJustBelowOneDay() {
        XCTAssertEqual(label(secondsAgo: 86399), "Today")
    }

    func testRelativeDayYesterdayAtExactlyOneDay() {
        XCTAssertEqual(label(secondsAgo: 86400), "Yesterday")
    }

    func testRelativeDayYesterdayJustBelowTwoDays() {
        XCTAssertEqual(label(secondsAgo: 172799), "Yesterday")
    }

    func testRelativeDayTwoDaysAgoAtBoundary() {
        XCTAssertEqual(label(secondsAgo: 172800), "2 days ago")
    }

    func testRelativeDayFractionalDaysFloorDown() {
        XCTAssertEqual(label(secondsAgo: 172800 + 0.5), "2 days ago")
        XCTAssertEqual(label(secondsAgo: 86400 * 2.5), "2 days ago")
    }

    func testRelativeDayManyDays() {
        XCTAssertEqual(label(secondsAgo: 86400 * 3), "3 days ago")
        XCTAssertEqual(label(secondsAgo: 86400 * 30), "30 days ago")
        XCTAssertEqual(label(secondsAgo: 86400 * 365), "365 days ago")
    }

    func testRelativeDayFutureDatesReadAsJustNow() {
        XCTAssertEqual(Ctl.formatRelativeDay(now.addingTimeInterval(100), now: now), "Just now")
        XCTAssertEqual(Ctl.formatRelativeDay(now.addingTimeInterval(86400 * 5), now: now), "Just now")
    }

    func testRelativeDayDefaultsToCurrentTime() {
        XCTAssertEqual(Ctl.formatRelativeDay(Date()), "Just now")
    }

    // MARK: - Google suggestion cache cap

    func testCacheStoresUnderCapacityWithoutClearing() {
        var cache: [String: [String]] = [:]
        for i in 0..<100 {
            Ctl.storeSuggestions(["s\(i)"], forKey: "k\(i)", in: &cache)
        }
        XCTAssertEqual(cache.count, 100)
        XCTAssertEqual(cache["k0"], ["s0"])
        XCTAssertEqual(cache["k99"], ["s99"])
    }

    func testCacheClearsWhenInsertingPastOneHundred() {
        var cache: [String: [String]] = [:]
        for i in 0..<100 {
            Ctl.storeSuggestions(["s\(i)"], forKey: "k\(i)", in: &cache)
        }
        Ctl.storeSuggestions(["fresh"], forKey: "new", in: &cache)
        XCTAssertEqual(cache.count, 1)
        XCTAssertEqual(cache["new"], ["fresh"])
        XCTAssertNil(cache["k0"])
    }

    func testCacheEmptyStartAcceptsFirstEntry() {
        var cache: [String: [String]] = [:]
        Ctl.storeSuggestions([], forKey: "empty", in: &cache)
        XCTAssertEqual(cache["empty"], [])
        XCTAssertEqual(cache.count, 1)
    }

    func testCacheSecondClearCycleStartsFresh() {
        var cache: [String: [String]] = [:]
        for i in 0..<250 {
            Ctl.storeSuggestions([String(i)], forKey: "k\(i)", in: &cache)
        }
        XCTAssertLessThanOrEqual(cache.count, 100)
        XCTAssertEqual(cache["k249"], ["249"])
    }

    // MARK: - Favorites grid row math

    private func gridWith(count: Int, expanded: Bool = false) -> PopoverFavoritesReorderGridView {
        let grid = PopoverFavoritesReorderGridView(origin: .zero, contentWidth: 446, btnExtraW: 0, isDark: false)
        let entries = (0..<count).map { bookmark("e\($0)", "Site \($0)", "https://site\($0).example/") }
        grid.configure(entries: entries, expanded: expanded)
        return grid
    }

    func testFavoriteGridHasNoItemShadows() {
        let grid = gridWith(count: 2)
        XCTAssertFalse(grid.subviews.isEmpty)
        func checkLayers(_ view: NSView) {
            XCTAssertEqual(view.layer?.shadowOpacity ?? 0, 0)
            view.subviews.forEach { checkLayers($0) }
        }
        checkLayers(grid)
    }

    func testGridHeightClampsToOneRow() {
        XCTAssertEqual(PopoverFavoritesReorderGridView.height(forVisibleRows: 0), 104)
        XCTAssertEqual(PopoverFavoritesReorderGridView.height(forVisibleRows: -2), 104)
        XCTAssertEqual(PopoverFavoritesReorderGridView.height(forVisibleRows: 1), 104)
    }

    func testGridHeightForMultipleRows() {
        XCTAssertEqual(PopoverFavoritesReorderGridView.height(forVisibleRows: 2), 208)
        XCTAssertEqual(PopoverFavoritesReorderGridView.height(forVisibleRows: 5), 520)
    }

    func testGridRowCountBoundaries() {
        let expectations: [(Int, Int)] = [(0, 1), (1, 1), (6, 1), (7, 2), (12, 2), (13, 3)]
        for (count, rows) in expectations {
            XCTAssertEqual(gridWith(count: count).totalRowCount(), rows, "entries \(count)")
        }
    }

    func testGridVisibleRowsCollapseToTwo() {
        XCTAssertEqual(gridWith(count: 13).visibleRowCount(expanded: false), 2)
        XCTAssertEqual(gridWith(count: 13).visibleRowCount(expanded: true), 3)
        XCTAssertEqual(gridWith(count: 3).visibleRowCount(expanded: false), 1)
        XCTAssertEqual(gridWith(count: 0).visibleRowCount(expanded: true), 1)
    }

    func testGridSlotRectsUseSixColumnsAndRowStep() {
        let grid = gridWith(count: 13)
        XCTAssertEqual(grid.slotRect(for: 0), NSRect(x: 0, y: 0, width: 66, height: 102))
        XCTAssertEqual(grid.slotRect(for: 5).origin.x, 5 * 76, accuracy: 0.001)
        XCTAssertEqual(grid.slotRect(for: 5).origin.y, 0, accuracy: 0.001)
        XCTAssertEqual(grid.slotRect(for: 6).origin.x, 0, accuracy: 0.001)
        XCTAssertEqual(grid.slotRect(for: 6).origin.y, 104, accuracy: 0.001)
        XCTAssertEqual(grid.slotRect(for: 12).origin.y, 208, accuracy: 0.001)
    }

    // MARK: - Autocomplete bold-prefix range

    func testBoldPrefixLengthMatchesCaseInsensitively() {
        XCTAssertEqual(PopoverAutocompleteRowView.boldPrefixLength(title: "Apple", query: "app"), 3)
        XCTAssertEqual(PopoverAutocompleteRowView.boldPrefixLength(title: "apple", query: "APP"), 3)
        XCTAssertEqual(PopoverAutocompleteRowView.boldPrefixLength(title: "apple", query: "Apple"), 5)
    }

    func testBoldPrefixNilForEmptyQuery() {
        XCTAssertNil(PopoverAutocompleteRowView.boldPrefixLength(title: "Apple", query: ""))
    }

    func testBoldPrefixNilWhenNotAtStart() {
        XCTAssertNil(PopoverAutocompleteRowView.boldPrefixLength(title: "Apple", query: "pple"))
    }

    func testBoldPrefixNilWhenQueryLongerThanTitle() {
        XCTAssertNil(PopoverAutocompleteRowView.boldPrefixLength(title: "Apple", query: "apples"))
    }

    func testBoldPrefixNilForLeadingWhitespaceInQuery() {
        XCTAssertNil(PopoverAutocompleteRowView.boldPrefixLength(title: "Apple", query: " app"))
    }

    func testBoldPrefixUsesUTF16LengthForSurrogatePairs() {
        XCTAssertEqual(PopoverAutocompleteRowView.boldPrefixLength(title: "😀 smile", query: "😀"), 2)
    }

    func testBoldPrefixWithAccentedQuery() {
        XCTAssertEqual(PopoverAutocompleteRowView.boldPrefixLength(title: "Café au lait", query: "café"), 4)
        XCTAssertEqual(PopoverAutocompleteRowView.boldPrefixLength(title: "CAFÉ", query: "café"), 4)
    }

    // MARK: - Monogram letter

    func testMonogramUsesFirstLetterOfTitle() {
        XCTAssertEqual(PopoverBrandArtwork.monogramInitial(title: "apple", urlString: "https://apple.com"), "A")
    }

    func testMonogramSkipsPunctuationAndSpacesInTitle() {
        XCTAssertEqual(PopoverBrandArtwork.monogramInitial(title: "  !!! zebra", urlString: "https://z.example"), "Z")
    }

    func testMonogramAcceptsDigits() {
        XCTAssertEqual(PopoverBrandArtwork.monogramInitial(title: "1st Page", urlString: "https://x.example"), "1")
    }

    func testMonogramUsesUppercaseForAccentedLetters() {
        XCTAssertEqual(PopoverBrandArtwork.monogramInitial(title: "ñandú", urlString: "https://x.example"), "Ñ")
    }

    func testMonogramUsesCJKLetter() {
        XCTAssertEqual(PopoverBrandArtwork.monogramInitial(title: "日本語", urlString: "https://x.example"), "日")
    }

    func testMonogramSkipsEmojiInTitle() {
        XCTAssertEqual(PopoverBrandArtwork.monogramInitial(title: "😀 smile", urlString: "https://x.example"), "S")
    }

    func testMonogramFallsBackToDomainWhenTitleBlank() {
        XCTAssertEqual(PopoverBrandArtwork.monogramInitial(title: "", urlString: "https://www.github.com/x"), "G")
        XCTAssertEqual(PopoverBrandArtwork.monogramInitial(title: "!!!", urlString: "https://www.example.org"), "E")
    }

    func testMonogramFallsBackToWWhenNothingUsable() {
        XCTAssertEqual(PopoverBrandArtwork.monogramInitial(title: "", urlString: ""), "W")
    
        XCTAssertEqual(PopoverBrandArtwork.monogramInitial(title: "   ", urlString: "https://---.--"), "W")
    }

    // MARK: - Artwork aspect rects

    func testAspectFillWideImageIntoSquareCropsSides() {
        let r = AddressBarPopoverController.aspectFillRect(for: NSSize(width: 200, height: 100), in: NSRect(x: 0, y: 0, width: 100, height: 100))
        XCTAssertEqual(r, NSRect(x: -50, y: 0, width: 200, height: 100))
    }

    func testAspectFitWideImageIntoSquareLetterboxes() {
        let r = AddressBarPopoverController.aspectFitRect(for: NSSize(width: 200, height: 100), in: NSRect(x: 0, y: 0, width: 100, height: 100))
        XCTAssertEqual(r, NSRect(x: 0, y: 25, width: 100, height: 50))
    }

    func testAspectFillTallImageCropsTopAndBottom() {
        let r = AddressBarPopoverController.aspectFillRect(for: NSSize(width: 50, height: 200), in: NSRect(x: 0, y: 0, width: 100, height: 100))
        XCTAssertEqual(r, NSRect(x: 0, y: -150, width: 100, height: 400))
    }

    func testAspectFitTallImageCentersHorizontally() {
        let r = AddressBarPopoverController.aspectFitRect(for: NSSize(width: 50, height: 200), in: NSRect(x: 0, y: 0, width: 100, height: 100))
        XCTAssertEqual(r, NSRect(x: 37.5, y: 0, width: 25, height: 100))
    }

    func testAspectRectsRespectRectOrigin() {
        let r = AddressBarPopoverController.aspectFitRect(for: NSSize(width: 100, height: 50), in: NSRect(x: 10, y: 20, width: 50, height: 50))
        XCTAssertEqual(r, NSRect(x: 10, y: 32.5, width: 50, height: 25))
    }

    func testAspectFillSmallImageScalesUp() {
        let r = AddressBarPopoverController.aspectFillRect(for: NSSize(width: 100, height: 50), in: NSRect(x: 0, y: 0, width: 300, height: 300))
        XCTAssertEqual(r, NSRect(x: -150, y: 0, width: 600, height: 300))
    }

    func testAspectRectsNilForEmptyOrNegativeSize() {
        let rect = NSRect(x: 0, y: 0, width: 100, height: 100)
        XCTAssertNil(AddressBarPopoverController.aspectFillRect(for: .zero, in: rect))
        XCTAssertNil(AddressBarPopoverController.aspectFitRect(for: NSSize(width: 0, height: 10), in: rect))
        XCTAssertNil(AddressBarPopoverController.aspectFillRect(for: NSSize(width: -4, height: 10), in: rect))
    }

    func testAspectSquareImageFillsExactly() {
        let rect = NSRect(x: 5, y: 5, width: 90, height: 90)
        XCTAssertEqual(AddressBarPopoverController.aspectFillRect(for: NSSize(width: 30, height: 30), in: rect), rect)
        XCTAssertEqual(AddressBarPopoverController.aspectFitRect(for: NSSize(width: 30, height: 30), in: rect), rect)
    }

    // MARK: - Habit learning, URL quality filtering, root synthesis, shorthand & search intent

    func testLearnedRootDomainMatchesCanonicalKeyAndWinsTopHit() {
        // Regression: previously SuggestionUsageStore omitted "/" on root URLs while AddressBarPopover
        // added "/", so learned boosts always missed for root domains like https://github.com/.
        seedHistory([
            (title: "GitLab Home", url: "https://gitlab.com/"),
            (title: "GitLab Home", url: "https://gitlab.com/"),
            (title: "GitHub", url: "https://github.com/"),
        ])
        SuggestionUsageStore.shared.recordURLSelection(
            query: "gi",
            url: URL(string: "https://github.com/")!,
            title: "GitHub",
            isPrivate: false
        )
        let items = build("gi")
        XCTAssertEqual(items.first?.style, .topHit)
        XCTAssertEqual(urlOf(items[0])?.host, "github.com")
    }

    func testSearchResultAndAuthAndCDNURLsFilteredAndSearchQueryHarvested() {
        seedHistory([
            (title: "redd - Google'da Ara", url: "https://www.google.com/search?q=redd+macos"),
            (title: "Sign in - Google Accounts", url: "https://accounts.google.com/v3/signin/identifier?dsh=123"),
            (title: "Image", url: "https://i.redd.it/abc123.png"),
            (title: "Reddit", url: "https://www.reddit.com/"),
        ])
        let items = build("red")
        // Top Hit must be reddit.com, NOT google.com/search?q=redd+macos and NOT i.redd.it
        XCTAssertEqual(items.first?.style, .topHit)
        XCTAssertEqual(urlOf(items[0])?.host, "www.reddit.com")
        // Harvested past search "redd macos" must appear in Search Suggestions with clock icon
        let searchTitles = items.filter { $0.style == .googleSuggestion }.map(\.title)
        XCTAssertTrue(searchTitles.contains("redd macos"), "Expected harvested search query in \(searchTitles)")
        // No raw search-result or CDN URL should leak into Bookmarks and History
        let urlRows = items.compactMap { urlOf($0)?.absoluteString }
        XCTAssertFalse(urlRows.contains { $0.contains("google.com/search") || $0.contains("i.redd.it") })

        // accounts.google.com must not pollute normal "google" queries
        let googleItems = build("goog")
        let googleURLs = googleItems.compactMap { urlOf($0)?.host }
        XCTAssertFalse(googleURLs.contains("accounts.google.com"))
    }

    func testRootOriginSynthesizedForFrequentDeepOnlyDomain() {
        seedHistory([
            (title: "Swift - Wikipedia", url: "https://en.wikipedia.org/wiki/Swift"),
            (title: "Rust - Wikipedia", url: "https://en.wikipedia.org/wiki/Rust"),
            (title: "C++ - Wikipedia", url: "https://en.wikipedia.org/wiki/C%2B%2B"),
        ])
        let items = build("en.wik")
        XCTAssertEqual(items.first?.style, .topHit)
        XCTAssertEqual(urlOf(items[0])?.absoluteString, "https://en.wikipedia.org/")
    }

    func testRootOriginBeatsDeepSubpageOnHostPrefixUnlessDeepHabitLearned() {
        seedHistory([
            (title: "Reddit Home", url: "https://www.reddit.com/"),
            (title: "Some Thread", url: "https://www.reddit.com/r/MacOS/comments/xyz/long_slug?utm_source=share"),
            (title: "Some Thread", url: "https://www.reddit.com/r/MacOS/comments/xyz/long_slug?utm_source=share"),
        ])
        let beforeLearn = build("red")
        XCTAssertEqual(urlOf(beforeLearn[0])?.path, "/")

        // Explicitly choosing the deep URL for "red" repeatedly teaches the habit
        let deepURL = URL(string: "https://www.reddit.com/r/MacOS/comments/xyz/long_slug")!
        SuggestionUsageStore.shared.recordURLSelection(query: "red", url: deepURL, title: "r/MacOS Thread", isPrivate: false)
        SuggestionUsageStore.shared.recordURLSelection(query: "red", url: deepURL, title: "r/MacOS Thread", isPrivate: false)
        let afterLearn = build("red")
        XCTAssertEqual(urlOf(afterLearn[0])?.path, "/r/MacOS/comments/xyz/long_slug")
    }

    func testCamelCaseShorthandAndOneEditTypoMatchFamiliarDomains() {
        for _ in 0..<3 {
            AssetLoader.shared.recordHistoryVisit(url: URL(string: "https://www.youtube.com/")!, title: "YouTube", visitedAt: Date())
            AssetLoader.shared.recordHistoryVisit(url: URL(string: "https://www.reddit.com/")!, title: "Reddit", visitedAt: Date())
        }
        let ytItems = build("yt")
        XCTAssertEqual(ytItems.first?.style, .topHit)
        XCTAssertEqual(urlOf(ytItems[0])?.host, "www.youtube.com")

        let typoItems = build("reddt")
        XCTAssertEqual(typoItems.first?.style, .topHit)
        XCTAssertEqual(urlOf(typoItems[0])?.host, "www.reddit.com")
    }

    func testLearnedSearchIntentPreventsWeakURLFromHijackingSearch() {
        seedHistory([(title: "Weather Report Guide", url: "https://guide.example/article")])
        SuggestionUsageStore.shared.recordSearchSelection(query: "weather", searchQuery: "weather seattle", isPrivate: false)
        SuggestionUsageStore.shared.recordSearchSelection(query: "weather", searchQuery: "weather tomorrow", isPrivate: false)

        let items = build("weather")
        XCTAssertEqual(items.first?.style, .googleSuggestion, "Learned search intent should keep search first instead of hijacking to a weak title-matched URL")
        let searchTitles = items.filter { $0.style == .googleSuggestion }.map(\.title)
        XCTAssertTrue(searchTitles.contains("weather seattle"))
        XCTAssertTrue(searchTitles.contains("weather tomorrow"))
    }

    func testBookmarksAndHistoryAppliesPerDomainDiversity() {
        seedHistory([
            (title: "Alpha Post 1", url: "https://alpha.example/1"),
            (title: "Alpha Post 2", url: "https://alpha.example/2"),
            (title: "Alpha Post 3", url: "https://alpha.example/3"),
            (title: "Alpha Post 4", url: "https://alpha.example/4"),
            (title: "Beta Post 1", url: "https://beta.example/post"),
            (title: "Gamma Post 1", url: "https://gamma.example/post"),
        ])
        let items = build("post")
        let histHosts = items.filter { $0.style == .bookmarkOrHistory }.compactMap { urlOf($0)?.host }
        XCTAssertTrue(histHosts.contains("beta.example"), "Other matching domains must not be crowded out: \(histHosts)")
        XCTAssertTrue(histHosts.contains("gamma.example"), "Other matching domains must not be crowded out: \(histHosts)")
    }

    func testLearnedHabitsAreNeverExposedInPrivateMode() {
        SuggestionUsageStore.shared.recordURLSelection(query: "gh", url: URL(string: "https://github.com/")!, title: "GitHub", isPrivate: false)
        SuggestionUsageStore.shared.recordSearchSelection(query: "sw", searchQuery: "swift actors", isPrivate: false)

        let privURL = build("gh", isPrivate: true)
        XCTAssertFalse(privURL.contains { urlOf($0)?.host == "github.com" })

        let privSearch = build("sw", isPrivate: true)
        XCTAssertEqual(privSearch.filter { $0.style == .googleSuggestion }.map(\.title), ["sw"])
    }

    func testStationaryCursorHoverDoesNotStealHighlightUntilCursorMoves() {
        seedHistory([
            (title: "Alpha One", url: "https://alpha.example/one"),
            (title: "Alpha Two", url: "https://alpha.example/two"),
            (title: "Alpha Three", url: "https://alpha.example/three"),
        ])

        let win = NSWindow(
            contentRect: NSRect(x: 100, y: 100, width: 900, height: 600),
            styleMask: [.titled],
            backing: .buffered,
            defer: false
        )
        let anchor = NSView(frame: NSRect(x: 200, y: 540, width: 420, height: 32))
        win.contentView?.addSubview(anchor)

        let popover = AddressBarPopoverController()
        popover.show(
            below: anchor,
            in: win,
            query: "alpha",
            isDark: false,
            isPrivate: false,
            recentGroups: [],
            openTabs: [],
            activeDomain: ""
        )
        defer { popover.close(animated: false) }

        XCTAssertGreaterThanOrEqual(popover.suggestions.count, 3)
        XCTAssertEqual(popover.selectedIndex, 0)

        let parked = NSPoint(x: 400, y: 400)
        popover.suppressHoverUntilCursorMoves(at: parked)

        // Synthetic mouseEntered at the stationary cursor (or sub-2pt jitter) must not steal selection.
        popover.handleRowHover(at: 2, mouseLocation: parked)
        XCTAssertEqual(popover.selectedIndex, 0)
        popover.handleRowHover(at: 2, mouseLocation: NSPoint(x: parked.x + 1.0, y: parked.y + 0.5))
        XCTAssertEqual(popover.selectedIndex, 0)

        // Actually moving the cursor unlocks hover highlighting.
        let moved = NSPoint(x: parked.x + 6.0, y: parked.y)
        popover.handleRowHover(at: 2, mouseLocation: moved)
        XCTAssertEqual(popover.selectedIndex, 2)

        // Typing a new query re-suppresses hover at the cursor's location until it moves again.
        popover.update(
            query: "alph",
            isDark: false,
            isPrivate: false,
            recentGroups: [],
            openTabs: [],
            activeDomain: ""
        )
        XCTAssertEqual(popover.selectedIndex, 0)
        popover.suppressHoverUntilCursorMoves(at: moved)
        popover.handleRowHover(at: 1, mouseLocation: moved)
        XCTAssertEqual(popover.selectedIndex, 0)
    }

    func testVisibilitySuppressionSurvivesReopeningDuringDismissal() {
        let savedMotion = MotionPreference.overrideForTesting
        MotionPreference.overrideForTesting = false
        defer { MotionPreference.overrideForTesting = savedMotion }
        let win = NSWindow(contentRect: NSRect(x: 100, y: 100, width: 1000, height: 700),
                           styleMask: [.titled], backing: .buffered, defer: false)
        let anchor = NSView(frame: NSRect(x: 200, y: 630, width: 420, height: 32))
        win.contentView?.addSubview(anchor)
        let popover = AddressBarPopoverController()
        var visibility: [Bool] = []
        popover.onVisibilityChanged = { visibility.append($0) }
        func show() {
            popover.show(below: anchor, in: win, query: "example", isDark: false,
                         isPrivate: true, recentGroups: [], openTabs: [], activeDomain: "")
        }
        defer { popover.close(animated: false) }

        show()
        XCTAssertEqual(visibility.last, true)
        popover.close(animated: true)
        show()
        RunLoop.main.run(until: Date().addingTimeInterval(0.25))
        XCTAssertTrue(popover.isShown)
        XCTAssertEqual(visibility.last, true)
        popover.close(animated: false)
        XCTAssertEqual(visibility.last, false)
    }

    func testPopoverHeightAdaptsDynamicallyToSuggestionCount() throws {
        seedHistory([
            (title: "Alpha One", url: "https://alpha1.example/one"),
            (title: "Alpha Two", url: "https://alpha2.example/two"),
            (title: "Alpha Three", url: "https://alpha3.example/three"),
            (title: "Alpha Four", url: "https://alpha4.example/four"),
        ])

        let win = NSWindow(
            contentRect: NSRect(x: 100, y: 100, width: 1000, height: 700),
            styleMask: [.titled],
            backing: .buffered,
            defer: false
        )
        let anchor = NSView(frame: NSRect(x: 200, y: 630, width: 420, height: 32))
        win.contentView?.addSubview(anchor)

        let popover = AddressBarPopoverController()
        popover.show(
            below: anchor,
            in: win,
            query: "zzzunmatched999",
            isDark: false,
            isPrivate: true,
            recentGroups: [],
            openTabs: [],
            activeDomain: ""
        )
        defer { popover.close(animated: false) }

        let singleH = try XCTUnwrap(popover.currentPanelFrame?.height)
        XCTAssertEqual(popover.suggestions.count, 1)
        XCTAssertLessThan(singleH, 100, "1-item suggestion popover should stay compact")

        popover.update(
            query: "alpha",
            isDark: false,
            isPrivate: false,
            recentGroups: [],
            openTabs: [
                tab("t1", "Alpha Tab", "https://alpha-open.example/"),
            ],
            activeDomain: ""
        )
        let multiH = try XCTUnwrap(popover.currentPanelFrame?.height)
        XCTAssertGreaterThanOrEqual(popover.suggestions.count, 5)
        XCTAssertGreaterThan(multiH, singleH + 120, "popover height must grow when more suggestions match")

        popover.update(
            query: "zzzunmatched999",
            isDark: false,
            isPrivate: true,
            recentGroups: [],
            openTabs: [],
            activeDomain: ""
        )
        let shrunkH = try XCTUnwrap(popover.currentPanelFrame?.height)
        XCTAssertEqual(shrunkH, singleH, accuracy: 1.0, "popover height must shrink back when query narrows")
    }

    func testShowThenImmediateUpdateDoesNotRevertToStaleStartPopoverHeight() throws {
        let win = NSWindow(
            contentRect: NSRect(x: 100, y: 100, width: 1000, height: 760),
            styleMask: [.titled],
            backing: .buffered,
            defer: false
        )
        let anchor = NSView(frame: NSRect(x: 200, y: 690, width: 420, height: 32))
        win.contentView?.addSubview(anchor)

        let popover = AddressBarPopoverController()
        // 1. Open in Start Popover mode (tall ~560pt panel)
        popover.show(
            below: anchor,
            in: win,
            query: "",
            isDark: false,
            isPrivate: false,
            recentGroups: [],
            openTabs: [],
            activeDomain: ""
        )
        defer { popover.close(animated: false) }

        let startH = try XCTUnwrap(popover.currentPanelFrame?.height)
        XCTAssertGreaterThan(startH, 180, "start popover should be taller than a 1-item query popover")

        // 2. Immediately type a query BEFORE show()'s async entrance animation fires
        popover.update(
            query: "zzzunmatched999",
            isDark: false,
            isPrivate: true,
            recentGroups: [],
            openTabs: [],
            activeDomain: ""
        )
        let expectedQueryH = try XCTUnwrap(popover.currentPanelFrame?.height)
        XCTAssertLessThan(expectedQueryH, 100, "1-item query popover must be compact")

        // Pump the RunLoop past the 0.18s entrance animation duration
        RunLoop.main.run(until: Date().addingTimeInterval(0.32))

        let settledH = try XCTUnwrap(popover.currentPanelFrame?.height)
        XCTAssertEqual(settledH, expectedQueryH, accuracy: 1.0, "stale show() entrance animation must not revert panel back to start popover height")

        // 3. Also test mid-flight: close, re-show in Start Mode, let entrance animation start (30ms), then update
        popover.close(animated: false)
        popover.show(
            below: anchor,
            in: win,
            query: "",
            isDark: false,
            isPrivate: false,
            recentGroups: [],
            openTabs: [],
            activeDomain: ""
        )
        RunLoop.main.run(until: Date().addingTimeInterval(0.03))
        popover.update(
            query: "zzzunmatched999",
            isDark: false,
            isPrivate: true,
            recentGroups: [],
            openTabs: [],
            activeDomain: ""
        )
        RunLoop.main.run(until: Date().addingTimeInterval(0.32))

        let midFlightSettledH = try XCTUnwrap(popover.currentPanelFrame?.height)
        XCTAssertEqual(midFlightSettledH, expectedQueryH, accuracy: 1.0, "mid-flight show() animation must not leave a gap after update()")
    }

    func testRepositionRebuildsRowWidthsWhenAnchorWidthChanges() throws {
        let win = NSWindow(
            contentRect: NSRect(x: 100, y: 100, width: 1000, height: 760),
            styleMask: [.titled],
            backing: .buffered,
            defer: false
        )
        let anchor = NSView(frame: NSRect(x: 200, y: 690, width: 420, height: 32))
        win.contentView?.addSubview(anchor)

        let popover = AddressBarPopoverController()
        popover.show(
            below: anchor,
            in: win,
            query: "swift",
            isDark: false,
            isPrivate: true,
            recentGroups: [],
            openTabs: [],
            activeDomain: ""
        )
        defer { popover.close(animated: false) }

        let initialPanelW = try XCTUnwrap(popover.currentPanelFrame?.width)
        let initialRowW = try XCTUnwrap(popover.currentAutocompleteRowViews.first?.frame.width)
        XCTAssertEqual(initialRowW, initialPanelW - 16.0, accuracy: 0.5)

        // Expand anchor pill width so panelW increases from 580 -> 640
        anchor.frame.size.width = 600
        popover.repositionIfShown()

        let updatedPanelW = try XCTUnwrap(popover.currentPanelFrame?.width)
        let updatedRowW = try XCTUnwrap(popover.currentAutocompleteRowViews.first?.frame.width)
        XCTAssertGreaterThan(updatedPanelW, initialPanelW + 20)
        XCTAssertEqual(updatedRowW, updatedPanelW - 16.0, accuracy: 0.5, "row width must match resized panel without leaving a right-side gap")
    }

    func testQueryUpdateRecyclesAutocompleteRowViews() throws {
        let win = NSWindow(
            contentRect: NSRect(x: 100, y: 100, width: 1000, height: 760),
            styleMask: [.titled],
            backing: .buffered,
            defer: false
        )
        let anchor = NSView(frame: NSRect(x: 200, y: 690, width: 420, height: 32))
        win.contentView?.addSubview(anchor)

        let popover = AddressBarPopoverController()
        popover.show(
            below: anchor,
            in: win,
            query: "sw",
            isDark: false,
            isPrivate: true,
            recentGroups: [],
            openTabs: [],
            activeDomain: ""
        )
        defer { popover.close(animated: false) }

        let firstRow = try XCTUnwrap(popover.currentAutocompleteRowViews.first)
        popover.update(
            query: "swift",
            isDark: false,
            isPrivate: true,
            recentGroups: [],
            openTabs: [],
            activeDomain: ""
        )
        let recycledRow = try XCTUnwrap(popover.currentAutocompleteRowViews.first)
        XCTAssertTrue(firstRow === recycledRow, "query updates should recycle existing PopoverAutocompleteRowView instances")
        XCTAssertEqual(recycledRow.item.title, "swift")
    }

    func testAutocompleteRowConfiguresHDRDynamicRangeAccordingToSetting() {
        let prevRefractive = BrowserSettings.shared.refractiveGlassToolbar
        let prevDisabled = BrowserSettings.shared.disableToolbarGlassHDR
        defer {
            BrowserSettings.shared.refractiveGlassToolbar = prevRefractive
            BrowserSettings.shared.disableToolbarGlassHDR = prevDisabled
        }

        let item = Ctl.SuggestionItem(
            title: "Example",
            subtitle: "example.com",
            iconURLString: "https://example.com/",
            prefetchedIcon: nil,
            symbolName: "globe",
            style: .topHit,
            kind: .url(URL(string: "https://example.com/")!)
        )

        BrowserSettings.shared.refractiveGlassToolbar = true
        BrowserSettings.shared.disableToolbarGlassHDR = false
        let hdrRow = PopoverAutocompleteRowView(
            frame: NSRect(x: 0, y: 0, width: 560, height: 48),
            item: item,
            query: "ex",
            isSelected: true,
            isDark: false
        )
        if #available(macOS 26.0, *) {
            XCTAssertEqual(hdrRow.layer?.preferredDynamicRange, .high)
            XCTAssertEqual(hdrRow.layer?.contentsFormat, .RGBA16Float)
        }

        let bookmark = Ctl.SuggestionItem(
            title: "My Example", subtitle: "example.com", iconURLString: "",
            prefetchedIcon: nil, symbolName: "globe", style: .bookmarkOrHistory, kind: item.kind
        )
        hdrRow.reconfigure(frame: hdrRow.frame, item: bookmark, query: "ex", isSelected: true, isDark: false)
        XCTAssertEqual(hdrRow.layer?.preferredDynamicRange, .high)
        XCTAssertEqual(hdrRow.layer?.contentsFormat, .RGBA16Float)
        hdrRow.setSelected(false)
        XCTAssertEqual(hdrRow.layer?.preferredDynamicRange, .standard)
        hdrRow.setSelected(true)
        XCTAssertEqual(hdrRow.layer?.preferredDynamicRange, .high)
        BrowserSettings.shared.disableToolbarGlassHDR = true
        hdrRow.syncDynamicRange()
        XCTAssertEqual(hdrRow.layer?.preferredDynamicRange, .standard)

        hdrRow.reconfigure(frame: hdrRow.frame, item: item, query: "ex", isSelected: true, isDark: false)
        if #available(macOS 26.0, *) {
            XCTAssertEqual(hdrRow.layer?.preferredDynamicRange, .standard)
            XCTAssertEqual(hdrRow.layer?.contentsFormat, .RGBA8Uint)
        }
    }

    func testTypingPerformanceWithLargeHistoryAndUsageStore() {
        let now = Date()
        for i in 0..<1500 {
            let url = URL(string: "https://site\(i % 250).example.com/articles/item-\(i)?utm_source=test")!
            AssetLoader.shared.recordHistoryVisit(
                url: url,
                title: "Article \(i) on Site \(i % 250)",
                visitedAt: now.addingTimeInterval(Double(-i * 60))
            )
            if i < 600 {
                SuggestionUsageStore.shared.recordURLSelection(
                    query: "prefix\(i)",
                    url: url,
                    title: "Article \(i)",
                    isPrivate: false,
                    now: now
                )
            }
        }

        // Warm the history snapshot once (simulates opening the popover).
        controller.buildQuerySuggestions(query: "i")

        // Measure 10 rapid keystrokes matching the user's exact scenario ("io" .. "iofjiorejfo").
        let queries = ["io", "iof", "iofj", "iofji", "iofjio", "iofjior", "iofjiore", "iofjiorej", "iofjiorejf", "iofjiorejfo"]
        let t0 = CFAbsoluteTimeGetCurrent()
        for q in queries {
            controller.buildQuerySuggestions(query: q)
        }
        let elapsedMs = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0
        let avgMs = elapsedMs / Double(queries.count)
        // Debug (-Onone) builds on shared CI runners take ~15-20ms per keystroke; 50ms catches
        // O(N^2) or synchronous disk-IO regressions (hundreds of ms) without flaking on CI VMs.
        XCTAssertLessThan(avgMs, 50.0, "Per-keystroke suggestion build must stay under 50ms even with large history and usage store (was \(avgMs)ms)")
    }

    func testCompletionTextResolvesSearchURLAndSwitchToTabItems() {
        let searchItem = AddressBarPopoverController.SuggestionItem(
            title: "google ai studio",
            subtitle: "",
            iconURLString: "",
            prefetchedIcon: nil,
            symbolName: "clock.arrow.circlepath",
            style: .googleSuggestion,
            kind: .search("google ai studio")
        )
        XCTAssertEqual(
            AddressBarPopoverController.completionText(for: searchItem, typedQuery: "goo"),
            "google ai studio"
        )

        let urlItem = AddressBarPopoverController.SuggestionItem(
            title: "Google",
            subtitle: "google.com",
            iconURLString: "https://www.google.com/",
            prefetchedIcon: nil,
            symbolName: nil,
            style: .topHit,
            kind: .url(URL(string: "https://www.google.com/")!)
        )
        XCTAssertEqual(
            AddressBarPopoverController.completionText(for: urlItem, typedQuery: "goo"),
            "google.com"
        )
        XCTAssertEqual(
            AddressBarPopoverController.completionText(for: urlItem, typedQuery: "www.goo"),
            "www.google.com"
        )
        XCTAssertEqual(
            AddressBarPopoverController.completionText(for: urlItem, typedQuery: "https://www.goo"),
            "https://www.google.com"
        )

        let tabItem = AddressBarPopoverController.SuggestionItem(
            title: "Google Gemini",
            subtitle: "gemini.google.com • Opened Tab",
            iconURLString: "https://gemini.google.com/app",
            prefetchedIcon: nil,
            symbolName: nil,
            style: .switchToTab,
            kind: .switchToTab("tab-1")
        )
        XCTAssertEqual(
            AddressBarPopoverController.completionText(for: tabItem, typedQuery: "gem"),
            "gemini.google.com/app"
        )
    }

    func testMoveSelectionAndHoverEmitHighlightedSuggestionCompletion() {
        let window = NSWindow(
            contentRect: NSRect(x: 100, y: 100, width: 900, height: 600),
            styleMask: [.titled, .closable, .resizable],
            backing: .buffered,
            defer: false
        )
        let anchor = NSView(frame: NSRect(x: 200, y: 540, width: 320, height: 32))
        window.contentView?.addSubview(anchor)
        defer {
            controller.close(animated: false)
            window.orderOut(nil)
        }

        AssetLoader.shared.recordHistoryVisit(
            url: URL(string: "https://www.google.com/")!,
            title: "Google",
            visitedAt: Date()
        )
        SuggestionUsageStore.shared.recordSearchSelection(
            query: "goo",
            searchQuery: "google ai studio",
            isPrivate: false,
            now: Date()
        )

        var events: [(text: String?, explicit: Bool)] = []
        controller.onHighlightedSuggestionChanged = { text, explicit in
            events.append((text, explicit))
        }

        controller.show(
            below: anchor,
            in: window,
            query: "goo",
            isDark: false,
            isPrivate: false,
            recentGroups: [],
            openTabs: [],
            activeDomain: ""
        )

        // Initial show emits automatic Top Hit selection (isExplicitSelection == false).
        XCTAssertEqual(events.last?.text, "google.com")
        XCTAssertEqual(events.last?.explicit, false)

        // Moving down to "goo" and then "google ai studio" emits explicit highlights.
        controller.moveSelection(delta: 1)
        XCTAssertEqual(events.last?.text, "goo")
        XCTAssertEqual(events.last?.explicit, true)

        controller.moveSelection(delta: 1)
        XCTAssertEqual(events.last?.text, "google ai studio")
        XCTAssertEqual(events.last?.explicit, true)

        // Hovering back to index 0 after pointer moves emits explicit highlight for Top Hit.
        controller.handleRowHover(at: 0, mouseLocation: NSPoint(x: 9999, y: 9999))
        XCTAssertEqual(events.last?.text, "google.com")
        XCTAssertEqual(events.last?.explicit, true)
    }
}
