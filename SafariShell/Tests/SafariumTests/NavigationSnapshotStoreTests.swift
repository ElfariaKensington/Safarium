import AppKit
import XCTest
@testable import Safarium

final class NavigationSnapshotStoreTests: HermeticTestCase {
    private func jpeg() throws -> Data {
        let bitmap = try XCTUnwrap(NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: 64,
            pixelsHigh: 64, bitsPerSample: 8, samplesPerPixel: 3, hasAlpha: false,
            isPlanar: false, colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0))
        return try XCTUnwrap(bitmap.representation(using: .jpeg, properties: [:]))
    }

    func testQueuedPrewarmCannotReplaceNewerSameLengthFrame() throws {
        let queue = DispatchQueue(label: "snapshot-replacement-test")
        let gate = DispatchSemaphore(value: 0)
        queue.async { gate.wait() }
        let store = NavigationSnapshotStore(decodeQueue: queue)
        let data = try jpeg()
        store.storeJPEG(data, tabID: "tab", entryID: 1, logicalSize: CGSize(width: 640, height: 480),
                        backingScale: 1, backgroundColor: .white)
        store.prewarm(tabID: "tab", entryIDs: [1, 1])
        // Same compressed length, newer viewport and palette. The old decoder must not enter the hot cache.
        store.storeJPEG(data, tabID: "tab", entryID: 1, logicalSize: CGSize(width: 960, height: 720),
                        backingScale: 1, backgroundColor: .black)
        gate.signal()
        queue.sync {}
        let snapshot = try XCTUnwrap(store.snapshot(tabID: "tab", entryID: 1))
        XCTAssertEqual(snapshot.logicalSize, CGSize(width: 960, height: 720))
        XCTAssertEqual(snapshot.backgroundColor, .black)
    }

    func testQueuedPrewarmCannotReplaceNewNativeImage() throws {
        let queue = DispatchQueue(label: "snapshot-native-replacement-test")
        let gate = DispatchSemaphore(value: 0)
        queue.async { gate.wait() }
        let store = NavigationSnapshotStore(decodeQueue: queue)
        store.storeJPEG(try jpeg(), tabID: "tab", entryID: 1,
                        logicalSize: CGSize(width: 640, height: 480), backingScale: 1, backgroundColor: .white)
        store.prewarm(tabID: "tab", entryIDs: [1])
        let replacement = NSImage(size: NSSize(width: 960, height: 720))
        store.storeImage(replacement, tabID: "tab", entryID: 1,
                         logicalSize: replacement.size, backgroundColor: .black)
        gate.signal()
        queue.sync {}
        XCTAssertTrue(store.snapshot(tabID: "tab", entryID: 1)?.image === replacement)
    }

    func testRemovedTabCannotBeResurrectedByQueuedPrewarm() throws {
        let queue = DispatchQueue(label: "snapshot-removal-test")
        let gate = DispatchSemaphore(value: 0)
        queue.async { gate.wait() }
        let store = NavigationSnapshotStore(decodeQueue: queue)
        store.storeJPEG(try jpeg(), tabID: "tab", entryID: 1,
                        logicalSize: CGSize(width: 640, height: 480), backingScale: 1, backgroundColor: .black)
        store.prewarm(tabID: "tab", entryIDs: [1])
        store.removeTab("tab")
        gate.signal()
        queue.sync {}
        XCTAssertNil(store.snapshot(tabID: "tab", entryID: 1))
    }
}
