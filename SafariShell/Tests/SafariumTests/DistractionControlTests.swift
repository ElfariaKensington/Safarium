import XCTest
@testable import Safarium

final class DistractionControlTests: HermeticTestCase {

    func testStorePersistsDeduplicatesAndClearsPerHost() {
        let tmp = FileManager.default.temporaryDirectory
            .appendingPathComponent("distraction-test-\(UUID().uuidString).json")
        defer { try? FileManager.default.removeItem(at: tmp) }

        let store = DistractionControlStore(storeURL: tmp)
        XCTAssertEqual(store.hiddenCount(forHost: "www.google.com"), 0)

        store.addSelectors(["div.gb_1", "div.gb_1", "header#top"], forHost: "www.google.com")
        XCTAssertEqual(store.hiddenCount(forHost: "google.com"), 2)
        XCTAssertEqual(store.selectors(forHost: "GOOGLE.COM"), ["div.gb_1", "header#top"])
        XCTAssertEqual(store.hiddenCount(forHost: "apple.com"), 0)

        // Reload from disk in a fresh store instance.
        let reloaded = DistractionControlStore(storeURL: tmp)
        XCTAssertEqual(reloaded.selectors(forHost: "google.com"), ["div.gb_1", "header#top"])

        reloaded.clearSelectors(forHost: "www.google.com")
        XCTAssertEqual(reloaded.hiddenCount(forHost: "google.com"), 0)
    }

    func testPageMenuShowsHideAndShowRowsAccordingToHiddenCount() {
        let ctl = PageMenuPopoverController()
        let vc = ctl.contentVC

        let stateZero = PageMenuPopoverController.State(
            domain: "google.com",
            zoomFactor: 1.0,
            isDarkAppearance: false,
            hiddenItemCount: 0,
            isDistractionControlAvailable: true
        )
        vc.apply(state: stateZero)
        XCTAssertFalse(vc.hideDistractingRow.isHidden)
        XCTAssertTrue(vc.showHiddenRow.isHidden)
        XCTAssertEqual(vc.allRows.count, 5)

        let stateOne = PageMenuPopoverController.State(
            domain: "google.com",
            zoomFactor: 1.0,
            isDarkAppearance: false,
            hiddenItemCount: 2,
            isDistractionControlAvailable: true
        )
        vc.apply(state: stateOne)
        XCTAssertFalse(vc.hideDistractingRow.isHidden)
        XCTAssertFalse(vc.showHiddenRow.isHidden)
        XCTAssertEqual(vc.allRows.count, 6)
        XCTAssertGreaterThan(
            PageMenuPopoverController.popoverSize(for: stateOne).height,
            PageMenuPopoverController.popoverSize(for: stateZero).height
        )
    }

    func testAddressBarDistractionModeCollapsesTabsAndTracksHiddenCount() {
        let bar = CompactTabAddressBar(frame: NSRect(x: 0, y: 0, width: 720, height: 36))
        bar.update(items: [
            TabPresentationItem(id: "t1", title: "YouTube", url: URL(string: "https://youtube.com")!, favicon: nil, isLoading: false, progress: 1.0, isActive: false, isPinned: false),
            TabPresentationItem(id: "t2", title: "Google", url: URL(string: "https://google.com")!, favicon: nil, isLoading: false, progress: 1.0, isActive: true, isPinned: false)
        ], animated: false)
        XCTAssertEqual(bar.displayedItems.count, 2)
        XCTAssertFalse(bar.isDistractionControlActive)
        XCTAssertFalse(bar.isDistractionBadgeVisible)

        bar.setDistractionControlMode(active: true, sessionHiddenCount: 0)
        XCTAssertTrue(bar.isDistractionControlActive)
        XCTAssertEqual(bar.displayedItems.count, 1)
        XCTAssertEqual(bar.distractionStatusText, "Click an item to hide")

        bar.setDistractionControlMode(active: true, sessionHiddenCount: 1)
        XCTAssertEqual(bar.distractionStatusText, "1 item hidden")

        bar.setDistractionControlMode(active: true, sessionHiddenCount: 3)
        XCTAssertEqual(bar.distractionStatusText, "3 items hidden")

        bar.setDistractionControlMode(active: false, sessionHiddenCount: 0)
        XCTAssertFalse(bar.isDistractionControlActive)
        XCTAssertEqual(bar.displayedItems.count, 2)

        bar.setHiddenDistractingItemsCount(1)
        XCTAssertTrue(bar.isDistractionBadgeVisible)

        bar.setHiddenDistractingItemsCount(0)
        XCTAssertFalse(bar.isDistractionBadgeVisible)
    }
}
