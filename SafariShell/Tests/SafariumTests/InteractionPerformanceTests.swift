import AppKit
import XCTest
@testable import Safarium

@MainActor
final class InteractionPerformanceTests: HermeticTestCase {
    private func report(_ name: String, samples: [Double]) {
        let sorted = samples.sorted()
        print(String(format: "INTERACTION_PERF %@ median=%.3fms p95=%.3fms max=%.3fms n=%d",
                     name, sorted[sorted.count / 2] * 1000,
                     sorted[min(sorted.count - 1, Int(Double(sorted.count) * 0.95))] * 1000,
                     sorted.last! * 1000, sorted.count))
    }

    func testTabSwitchCostAndRapidSwitchCleanup() throws {
        let wc = SafariWindowController(engine: MockBrowserEngine())
        let window = try XCTUnwrap(wc.window)
        defer { window.close() }
        for i in 0..<40 {
            _ = wc.createNewTab(url: URL(string: "https://example.test/\(i)")!, activate: i == 0)
        }
        window.contentView?.layoutSubtreeIfNeeded()
        spinRunLoop(0.15)
        var samples: [Double] = []
        for i in 0..<120 {
            let start = CACurrentMediaTime()
            wc.selectTab(at: (i * 17) % 40, animatedTabBar: false)
            window.contentView?.layoutSubtreeIfNeeded()
            samples.append(CACurrentMediaTime() - start)
        }
        report("switch-40-tabs", samples: samples)
        let budget = ProcessInfo.processInfo.environment["CI"] == nil ? 1.0 / 60.0 : 1.0 / 30.0
        XCTAssertLessThan(samples.sorted()[114], budget, "95% of tab switches should fit within a frame")
        spinRunLoop(0.7)
        let visibleAboveOccluder = wc.webContentHostVisibleTabsAboveOccluderForTesting
        XCTAssertEqual(visibleAboveOccluder.count, 1, "Rapid switching must leave only the selected web tab visible above the occluder")
        let visibleTabViews = wc.webContentHostVisibleTabViewsForTesting
        XCTAssertLessThanOrEqual(visibleTabViews.count, 1 + wc.maxWarmBackgroundTabsForTesting,
                                 "Rapid switching must evict cold tabs beyond the warm background pool")
        XCTAssertEqual(wc.openTabCount, 40)
        XCTAssertFalse(wc.navigationTransitionCoordinator.isTransitionActive)
    }

    func testNativeNavigationSetupCost() throws {
        let wc = SafariWindowController(engine: MockBrowserEngine())
        let window = try XCTUnwrap(wc.window)
        defer { window.close() }
        window.setContentSize(NSSize(width: 1440, height: 900))
        wc.openInitialTabsIfNeeded()
        var samples: [Double] = []
        for _ in 0..<12 {
            wc.showStartPageInActiveTab()
            window.contentView?.layoutSubtreeIfNeeded()
            let start = CACurrentMediaTime()
            wc.openURLInActiveOrNewTab(URL(string: "https://example.test/performance")!)
            samples.append(CACurrentMediaTime() - start)
            XCTAssertTrue(wc.navigationTransitionCoordinator.isTransitionActive)
            spinRunLoop(0.2)
        }
        report("native-navigation-1440x900", samples: samples)
    }

    func testElasticScrollHotPathCostAndRestState() {
        let engine = ElasticScrollEngine()
        var samples: [Double] = []
        for _ in 0..<20 {
            engine.resetImmediately()
            engine.updateMetrics(scrollY: 0, contentHeight: 10000, viewportHeight: 800,
                                 canInnerScrollUp: false, canInnerScrollDown: false,
                                 isReloadableWebPage: true, isPageLoading: false)
            let start = CACurrentMediaTime()
            for _ in 0..<1000 {
                _ = engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: 2)
                _ = engine.handleDirectTouchEvent(phase: .changed, deltaX: 0, deltaY: -2)
            }
            samples.append((CACurrentMediaTime() - start) / 2000)
        }
        report("elastic-event", samples: samples)
        XCTAssertLessThan(samples.max() ?? 1, 0.00025, "Elastic event handling should use a small fraction of a 120 Hz frame")
        engine.resetImmediately()
        XCTAssertEqual(engine.currentOverscrollY, 0, accuracy: 0.001)
    }
}
