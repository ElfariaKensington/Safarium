import AppKit
import XCTest
@testable import Safarium

@MainActor
final class DownloadTabTests: T8WindowTestCase {
    private func download(complete: Bool = false, paused: Bool = false) -> BrowserDownloadItem {
        BrowserDownloadItem(id: 7, suggestedFileName: "sample.bin", fullPath: nil, url: nil,
                            totalBytes: 100, receivedBytes: complete ? 100 : 30,
                            percentComplete: complete ? 100 : 30, isInProgress: !complete && !paused,
                            isComplete: complete, isCanceled: false, isPaused: paused)
    }

    func testDownloadOnlyTabLeavesStripButSurvivesUntilCompletion() throws {
        for foreground in [true, false] {
            let (wc, _) = makeWindow()
            let opener = wc.createNewTab(url: url("https://example.com/"))
            let count = wc.openTabCount
            let child = try XCTUnwrap(wc.createNewTab(url: url("about:blank"), activate: foreground,
                                                      openedFromLink: true) as? T8SpyTab)
            wc.tabEngine(child, didStartDownload: download())
            XCTAssertEqual(wc.openTabCount, count)
            XCTAssertTrue(t8Tabs(wc)[t8ActiveIndex(wc)] === opener)
            XCTAssertFalse(child.closed)
            wc.tabEngine(child, didUpdateDownload: download(paused: true))
            XCTAssertFalse(child.closed)
            wc.tabEngine(child, didUpdateDownload: download(complete: true))
            XCTAssertTrue(child.closed)
        }
    }

    func testDownloadPreservesExistingPagesAndUserCreatedBlankTabs() {
        let (wc, _) = makeWindow()
        _ = wc.createNewTab(url: url("https://example.com/"))
        for (target, fromLink) in [("https://example.com/files", true), ("about:blank", false)] {
            let tab = wc.createNewTab(url: url(target), openedFromLink: fromLink)
            wc.tabEngine(tab, didStartDownload: download())
            XCTAssertTrue(t8Tabs(wc).contains { $0 === tab })
        }
    }
}
