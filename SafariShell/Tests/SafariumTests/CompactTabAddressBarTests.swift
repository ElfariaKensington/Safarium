import XCTest
import AppKit
@testable import Safarium

/// Shared offscreen hosting helpers for the T4 UI suites. Windows are never ordered on screen.
enum TabUIHost {
    /// Builds a borderless, never-ordered window whose content view is `container` sized to `size`.
    @MainActor
    static func window(containing container: NSView, size: NSSize) -> NSWindow {
        let w = NSWindow(contentRect: NSRect(origin: NSPoint(x: 120, y: 120), size: size),
                         styleMask: [.borderless], backing: .buffered, defer: false)
        w.isReleasedWhenClosed = false
        w.appearance = NSAppearance(named: .aqua)
        container.frame = NSRect(origin: .zero, size: size)
        w.contentView = container
        container.layoutSubtreeIfNeeded()
        return w
    }

    /// Unique named pasteboard so tests never touch the general clipboard.
    static func uniquePasteboard() -> NSPasteboard {
        NSPasteboard(name: NSPasteboard.Name("SafariumT4-\(UUID().uuidString)"))
    }

    static func solidImage(width: Int, height: Int) -> NSImage {
        guard width > 0, height > 0 else {
            return NSImage(size: NSSize(width: width, height: height))
        }
        let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: width, pixelsHigh: height,
                                   bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
                                   colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!
        rep.size = NSSize(width: width, height: height)
        let img = NSImage(size: NSSize(width: width, height: height))
        img.addRepresentation(rep)
        return img
    }
}

@MainActor
final class CompactTabAddressBarTests: HermeticTestCase {
    private var container: NSView!
    private var bar: CompactTabAddressBar!
    private var window: NSWindow!
    private var pasteboards: [NSPasteboard] = []
    private var leadingConstraint: NSLayoutConstraint!
    private var widthConstraint: NSLayoutConstraint!

    override func setUp() {
        super.setUp()
        MainActor.assumeIsolated { self.makeFixture() }
    }

    private func makeFixture() {
        _ = NSApplication.shared
        container = NSView()
        bar = CompactTabAddressBar(frame: .zero)
        container.addSubview(bar)
        bar.translatesAutoresizingMaskIntoConstraints = false
        leadingConstraint = bar.leadingAnchor.constraint(equalTo: container.leadingAnchor, constant: 100)
        widthConstraint = bar.widthAnchor.constraint(equalToConstant: 760)
        NSLayoutConstraint.activate([
            leadingConstraint,
            bar.topAnchor.constraint(equalTo: container.topAnchor, constant: 40),
            widthConstraint,
            bar.heightAnchor.constraint(equalToConstant: 36)
        ])
        window = TabUIHost.window(containing: container, size: NSSize(width: 1000, height: 120))
        bar.apply(theme: .defaultLight, animated: false)
        container.layoutSubtreeIfNeeded()
    }

    /// Applies items and forces the constraint/frame pass that real windows perform before hit-testing.
    private func load(_ items: [TabPresentationItem]) {
        bar.update(items: items)
        container.layoutSubtreeIfNeeded()
    }

    /// Resizes/moves the bar through its Auto Layout constraints (the bar ignores direct frame writes).
    private func place(x: CGFloat = 100, width: CGFloat) {
        leadingConstraint.constant = x
        widthConstraint.constant = width
        container.layoutSubtreeIfNeeded()
    }

    override func tearDown() {
        MainActor.assumeIsolated { self.dropFixture() }
        super.tearDown()
    }

    private func dropFixture() {
        for pb in pasteboards { pb.releaseGlobally() }
        pasteboards = []
        window.close()
        bar = nil
        container = nil
        window = nil
    }

    func testSelectedTabUsesNeutralOutlineInBothThemes() throws {
        let unwrappedBar = try XCTUnwrap(bar)
        let surface: NSView = try XCTUnwrap(uiPrivate(unwrappedBar, "activePillSurfaceView"))
        load([item("Other"),
              TabPresentationItem(id: "selected", title: "Selected", url: nil, favicon: nil,
                                  isLoading: false, progress: 0, isActive: false, isSelected: true),
              TabPresentationItem(id: "active", title: "Active", url: URL(string: "https://example.com"),
                                  favicon: nil, isLoading: false, progress: 0, isActive: true, isSelected: true)])
        for theme in [AdaptiveChromeTheme.defaultLight, .defaultDark] {
            bar.apply(theme: theme, animated: false)
            let border = try XCTUnwrap(surface.layer?.borderColor)
            let color = try XCTUnwrap(NSColor(cgColor: border)?.usingColorSpace(.sRGB))
            XCTAssertEqual(color.redComponent, color.greenComponent, accuracy: 0.001)
            XCTAssertEqual(color.blueComponent, color.greenComponent, accuracy: 0.001)
            XCTAssertGreaterThan(surface.layer?.borderWidth ?? 0, 0)
        }
    }

    // MARK: - helpers

    private func item(_ id: String, active: Bool = false, pinned: Bool = false, url: String? = nil,
                      title: String? = nil) -> TabPresentationItem {
        TabPresentationItem(id: id, title: title ?? id, url: url.flatMap { URL(string: $0) }, favicon: nil,
                            isLoading: false, progress: 0, isActive: active, isPinned: pinned)
    }

    private func pasteboard() -> NSPasteboard {
        let pb = TabUIHost.uniquePasteboard()
        pasteboards.append(pb)
        pb.clearContents()
        return pb
    }

    private func dropURL(fromString s: String) -> URL? {
        let pb = pasteboard()
        pb.setString(s, forType: .string)
        return CompactTabAddressBar.extractDroppedURL(from: pb)
    }

    private func dropURL(fromNSURL u: URL) -> URL? {
        let pb = pasteboard()
        pb.writeObjects([u as NSURL])
        return CompactTabAddressBar.extractDroppedURL(from: pb)
    }

    /// Converts a screen point to the pasteboard-free drop hit-test input for the bar.
    private func screenPoint(forBarPoint p: NSPoint) -> NSPoint {
        let inWin = bar.convert(p, to: nil)
        return window.convertToScreen(NSRect(origin: inWin, size: .zero)).origin
    }

    // MARK: - TabPresentationItem

    func testPresentationItemRetainsEveryField() {
        let fav = TabUIHost.solidImage(width: 4, height: 4)
        let url = URL(string: "https://example.com/a?b=1#c")
        let it = TabPresentationItem(id: "tab-1", title: "Example", url: url, favicon: fav,
                                     isLoading: true, progress: 0.42, isActive: true, isPinned: true)
        XCTAssertEqual(it.id, "tab-1")
        XCTAssertEqual(it.title, "Example")
        XCTAssertEqual(it.url, url)
        XCTAssertTrue(it.favicon === fav)
        XCTAssertTrue(it.isLoading)
        XCTAssertEqual(it.progress, 0.42)
        XCTAssertTrue(it.isActive)
        XCTAssertTrue(it.isPinned)
    }

    func testPresentationItemIsPinnedDefaultsToFalse() {
        let it = TabPresentationItem(id: "x", title: "", url: nil, favicon: nil,
                                     isLoading: false, progress: 0, isActive: false)
        XCTAssertFalse(it.isPinned)
        XCTAssertNil(it.url)
        XCTAssertNil(it.favicon)
        XCTAssertFalse(it.isActive)
    }

    func testPresentationItemKeepsEmptyTitleAndOutOfRangeProgressUnchanged() {
        let low = TabPresentationItem(id: "", title: "", url: nil, favicon: nil, isLoading: false, progress: -1, isActive: false)
        let high = TabPresentationItem(id: "u", title: "", url: nil, favicon: nil, isLoading: true, progress: 5.0, isActive: true)
        XCTAssertEqual(low.id, "")
        XCTAssertEqual(low.title, "")
        XCTAssertEqual(low.progress, -1)
        XCTAssertEqual(high.progress, 5.0)
    }

    func testPresentationItemPreservesUnicodeTitleAndURLWithPort() {
        let url = URL(string: "https://例子.测试:8443/路径?q=é")
        let it = TabPresentationItem(id: "u1", title: "🙂 Café — 日本語", url: url, favicon: nil,
                                     isLoading: false, progress: 1, isActive: false)
        XCTAssertEqual(it.title, "🙂 Café — 日本語")
        XCTAssertEqual(it.url?.port, 8443)
    }

    // MARK: - extractDroppedURL (string payloads)

    func testDropStringAcceptsHTTPS() {
        XCTAssertEqual(dropURL(fromString: "https://example.com/path?x=1")?.absoluteString, "https://example.com/path?x=1")
    }

    func testDropStringAcceptsHTTP() {
        XCTAssertEqual(dropURL(fromString: "http://example.org")?.absoluteString, "http://example.org")
    }

    func testDropStringTrimsSurroundingWhitespaceAndNewlines() {
        XCTAssertEqual(dropURL(fromString: "  \n https://example.com \t\n")?.absoluteString, "https://example.com")
    }

    func testDropStringBareDomainGetsHTTPSPrefix() {
        XCTAssertEqual(dropURL(fromString: "example.com")?.absoluteString, "https://example.com")
    }

    func testDropStringBareDomainWithPathGetsHTTPSPrefix() {
        XCTAssertEqual(dropURL(fromString: "news.ycombinator.com/item?id=1")?.absoluteString,
                       "https://news.ycombinator.com/item?id=1")
    }

    func testDropStringWithSpaceAndDotIsRejected() {
        XCTAssertNil(dropURL(fromString: "example com.net"))
    }

    func testDropStringPlainWordIsRejected() {
        XCTAssertNil(dropURL(fromString: "hello"))
    }

    func testDropStringEmptyAndWhitespaceOnlyAreRejected() {
        XCTAssertNil(dropURL(fromString: ""))
        XCTAssertNil(dropURL(fromString: "   \n\t "))
    }

    func testDropStringAcceptsLocalAndInternalSchemes() {
        XCTAssertEqual(dropURL(fromString: "file:///tmp/report.txt")?.scheme, "file")
        XCTAssertEqual(dropURL(fromString: "safarium://start")?.scheme, "safarium")
        XCTAssertEqual(dropURL(fromString: "chrome://settings")?.scheme, "chrome")
        XCTAssertEqual(dropURL(fromString: "view-source:https://example.com")?.scheme, "view-source")
    }

    func testDropStringSchemeMatchIsCaseInsensitive() {
        XCTAssertEqual(dropURL(fromString: "HTTPS://Example.com/Ab")?.scheme?.lowercased(), "https")
    }

    func testDropStringPlainJavascriptURLWithoutDotIsRejected() {
        XCTAssertNil(dropURL(fromString: "javascript:alert(1)"))
    }

    func testDropStringDataURLWithoutDotIsRejected() {
        XCTAssertNil(dropURL(fromString: "data:text/html,hi"))
    }

    func testDropStringUnsupportedSchemeIsNotPassedThroughAsItself() {
        // ftp:// is not on the allowlist, so it must not come back as an ftp URL.
        let u = dropURL(fromString: "ftp://example.com/file")
        XCTAssertNotEqual(u?.scheme?.lowercased(), "ftp")
    }

    func testDropStringJavascriptWithDotIsNotReturnedAsJavascriptScheme() {
        // The bare-domain fallback must never turn a javascript: payload into a javascript: URL.
        let u = dropURL(fromString: "javascript:alert('a.b')")
        XCTAssertNotEqual(u?.scheme?.lowercased(), "javascript")
    }

    func testDropStringJavascriptWithDotIsRejectedOutright() {
        // The bare-domain fallback yields nil here because "https://javascript:alert('a.b')" is not a valid URL.
        XCTAssertNil(dropURL(fromString: "javascript:alert('a.b')"))
    }

    // MARK: - extractDroppedURL (NSURL payloads)

    func testDropNSURLHTTPSIsAccepted() {
        XCTAssertEqual(dropURL(fromNSURL: URL(string: "https://apple.com/mac")!)?.absoluteString, "https://apple.com/mac")
    }

    func testDropNSURLJavascriptIsRejected() {
        XCTAssertNil(dropURL(fromNSURL: URL(string: "javascript:alert(document.cookie)")!))
    }

    func testDropNSURLDataIsRejected() {
        XCTAssertNil(dropURL(fromNSURL: URL(string: "data:text/html;base64,PHNjcmlwdD4=")!))
    }

    func testDropNSURLFileURLIsAccepted() {
        let u = dropURL(fromNSURL: URL(fileURLWithPath: "/tmp/file name.pdf"))
        XCTAssertEqual(u?.scheme, "file")
        XCTAssertEqual(u?.lastPathComponent, "file name.pdf")
    }

    func testDropNSURLWinsOverStringWhenBothPresent() {
        let pb = pasteboard()
        pb.writeObjects([URL(string: "https://first.example")! as NSURL])
        pb.setString("https://second.example", forType: .string)
        XCTAssertEqual(CompactTabAddressBar.extractDroppedURL(from: pb)?.host, "first.example")
    }

    func testDropEmptyPasteboardReturnsNil() {
        XCTAssertNil(CompactTabAddressBar.extractDroppedURL(from: pasteboard()))
    }

    // MARK: - editableURLString

    func testEditableURLNilAndSafariumSchemeYieldEmptyText() {
        XCTAssertEqual(bar.editableURLString(for: nil), "")
        XCTAssertEqual(bar.editableURLString(for: URL(string: "safarium://start")), "")
    }

    func testEditableURLStripsRootSlashOnly() {
        XCTAssertEqual(bar.editableURLString(for: URL(string: "https://example.com/")), "https://example.com")
    }

    func testEditableURLKeepsRootSlashWhenQueryPresent() {
        XCTAssertEqual(bar.editableURLString(for: URL(string: "https://example.com/?q=1")), "https://example.com/?q=1")
    }

    func testEditableURLKeepsRootSlashWhenFragmentPresent() {
        XCTAssertEqual(bar.editableURLString(for: URL(string: "https://example.com/#top")), "https://example.com/#top")
    }

    func testEditableURLKeepsTrailingSlashOnNonRootPath() {
        XCTAssertEqual(bar.editableURLString(for: URL(string: "https://example.com/a/")), "https://example.com/a/")
    }

    func testEditableURLLeavesPathWithoutTrailingSlashUnchanged() {
        XCTAssertEqual(bar.editableURLString(for: URL(string: "https://example.com/a/b?c=d")), "https://example.com/a/b?c=d")
    }

    func testEditableURLPreservesPercentEncodedUnicodePath() {
        let url = URL(string: "https://example.com/%E4%BD%A0%E5%A5%BD/")
        XCTAssertEqual(bar.editableURLString(for: url), "https://example.com/%E4%BD%A0%E5%A5%BD/")
    }

    func testEditableURLFileDirectoryKeepsSlash() {
        XCTAssertEqual(bar.editableURLString(for: URL(fileURLWithPath: "/tmp/", isDirectory: true)), "file:///tmp/")
    }

    // MARK: - focusRingGeometry

    func testFocusRingSingleSlotUsesTrackInsetAndThreePointFourStroke() {
        load([item("a", active: true, url: "https://example.com")])
        window.contentView?.layoutSubtreeIfNeeded()
        let geom = bar.focusRingGeometry(forPillFrame: NSRect(x: 2.5, y: 2.5, width: 200, height: 31))
        XCTAssertEqual(geom.lineWidth, 3.4, accuracy: 0.0001)
        XCTAssertEqual(geom.rect.origin.x, 1.7, accuracy: 0.0001)
        XCTAssertEqual(geom.rect.origin.y, 1.7, accuracy: 0.0001)
        XCTAssertEqual(geom.rect.height, SafariMetrics.tabPillHeight - 3.4, accuracy: 0.0001)
    }

    func testFocusRingMultiSlotOutsetsPillFrame() {
        load([item("a", active: true), item("b")])
        let pill = NSRect(x: 10, y: 2.5, width: 100, height: 31)
        let geom = bar.focusRingGeometry(forPillFrame: pill)
        XCTAssertEqual(geom.lineWidth, 3.1, accuracy: 0.0001)
        XCTAssertEqual(geom.rect, pill.insetBy(dx: -0.75, dy: -0.75))
    }

    func testFocusRingWithDropPlaceholderUsesMultiSlotGeometryEvenForSingleTab() {
        load([item("a", active: true)])
        bar.updateExternalDropPlaceholder(tabID: "ext", insertionIndex: 1)
        let pill = NSRect(x: 2.5, y: 2.5, width: 120, height: 31)
        let geom = bar.focusRingGeometry(forPillFrame: pill)
        XCTAssertEqual(geom.lineWidth, 3.1, accuracy: 0.0001)
        XCTAssertEqual(geom.rect, pill.insetBy(dx: -0.75, dy: -0.75))
    }

    func testFocusRingMultiSlotZeroSizeFrameStillInsetsByStrokeHalf() {
        load([item("a", active: true), item("b")])
        let geom = bar.focusRingGeometry(forPillFrame: .zero)
        XCTAssertEqual(geom.rect.size.width, 1.5, accuracy: 0.0001)
        XCTAssertEqual(geom.rect.size.height, 1.5, accuracy: 0.0001)
    }

    // MARK: - slot counts, fill width, centering

    func testEffectiveSlotCountIsAtLeastOneWhenEmpty() {
        load([])
        XCTAssertEqual(bar.effectiveSlotCount, 1)
    }

    func testEffectiveSlotCountCountsVisibleTabs() {
        load([item("a", active: true), item("b"), item("c")])
        XCTAssertEqual(bar.effectiveSlotCount, 3)
    }

    func testEffectiveSlotCountAddsOneForExternalPlaceholder() {
        load([item("a", active: true), item("b")])
        bar.updateExternalDropPlaceholder(tabID: "ext", insertionIndex: 0)
        XCTAssertEqual(bar.effectiveSlotCount, 3)
    }

    func testFillWidthSingleTabScalesWithContentWidth() {
        // Fixture container is 1000 pt -> Safari 27.3 floors natural tab width at 280 pt.
        load([item("a", active: true)])
        XCTAssertEqual(bar.computeFillWidth(), 280.0, accuracy: 0.0001)
        // At 1200 pt -> 290 pt; at 1440 pt -> 348 pt; at 1600 pt -> 387 pt.
        container.frame = NSRect(origin: .zero, size: NSSize(width: 1200, height: 120))
        XCTAssertEqual(bar.computeFillWidth(), 290.0, accuracy: 0.0001)
        container.frame = NSRect(origin: .zero, size: NSSize(width: 1440, height: 120))
        XCTAssertEqual(bar.computeFillWidth(), 348.0, accuracy: 0.0001)
    }

    func testFillWidthSingleTabWithSidebarOpenUsesSidebarWidth() {
        container.frame = NSRect(origin: .zero, size: NSSize(width: 1200, height: 120))
        bar.isSidebarOpen = true
        load([item("a", active: true)])
        XCTAssertEqual(bar.computeFillWidth(), SafariMetrics.activePillSingleTabSidebarWidth)
    }

    func testFillWidthGrowsWithEachRegularTabUntilAvailableWidth() {
        // Container 1000 pt -> natural singleW = 280 pt, 1 pt inter-tab gap.
        load([item("a", active: true), item("b"), item("c")])
        XCTAssertEqual(bar.computeFillWidth(), 760.0, accuracy: 0.0001)
        load([item("a", active: true), item("b")])
        XCTAssertEqual(bar.computeFillWidth(), 2 * 280.0 + 1.0, accuracy: 0.0001)
    }

    func testFillWidthForSlotCountOverridesDisplayedCount() {
        load([item("a", active: true)])
        XCTAssertEqual(bar.computeFillWidth(forSlotCount: 2), 2 * 280.0 + 1.0, accuracy: 0.0001)
    }

    func testFillWidthNeverExceedsBarBoundsOnNarrowTrack() {
        place(x: 100, width: 100)
        load([item("a", active: true), item("b")])
        // The track is never wider than the bar, otherwise its slots spill into the right-hand capsule.
        XCTAssertEqual(bar.computeFillWidth(), 100.0, accuracy: 0.0001)
    }

    func testFillWidthUsesDefaultTrackWhenBoundsTooSmall() {
        place(x: 100, width: 30)
        load([item("a", active: true), item("b")])
        // bounds.width <= 40 falls back to 760 available; natural 2 tabs at 1000 pt container = 2*280 + 1 = 561.
        XCTAssertEqual(bar.computeFillWidth(), 561.0, accuracy: 0.0001)
    }

    func testFillWidthCountsInactivePinnedTabsAsThirtySixPointsPlusFourPtGap() {
        load([item("a", active: true), item("p", pinned: true), item("b")])
        // 36 (pinned) + 4 (pinned group gap) + 280 + 1 + 280 = 601.
        XCTAssertEqual(bar.computeFillWidth(), 36.0 + 4.0 + 2 * 280.0 + 1.0, accuracy: 0.0001)
    }

    func testFillWidthPinnedOnlyTabsKeepActivePinnedAtFullWidth() {
        container.frame = NSRect(origin: .zero, size: NSSize(width: 1200, height: 120))
        load([item("a", active: true, pinned: true)])
        // An active pinned tab is not an inactive pinned slot: it still takes a full slot.
        XCTAssertEqual(bar.computeFillWidth(), SafariMetrics.activePillSingleTabWidth, accuracy: 0.0001)
    }

    func testFillWidthSingleAddressOnlyModeMatchesSafariStandaloneFormula() {
        container.frame = NSRect(origin: .zero, size: NSSize(width: 1200, height: 120))
        bar.singleAddressOnlyMode = true
        load([item("a", active: true), item("b")])
        // round(1200 * 0.365) + 40 = 478.
        XCTAssertEqual(bar.computeFillWidth(), 478.0, accuracy: 0.0001)
    }

    func testFillWidthSingleAddressOnlyModeClampsToAvailableOnNarrowBar() {
        place(x: 100, width: 320)
        bar.singleAddressOnlyMode = true
        load([item("a", active: true)])
        XCTAssertEqual(bar.computeFillWidth(), 320.0, accuracy: 0.0001)
    }

    func testTrackCenterOffsetCentersMultipleSlotsOnParentMidX() {
        // Parent midX = 500; bar frame midX = 100 + 380 = 480 -> offset +20 (clamped within +/-90 half-travel).
        load([item("a", active: true), item("b")])
        XCTAssertEqual(bar.computeTrackCenterOffset(slotCount: 2, trackWidth: 580), 20, accuracy: 0.0001)
    }

    func testTrackCenterOffsetIsZeroWithoutSuperviewOrTinyParent() {
        let lone = CompactTabAddressBar(frame: NSRect(x: 0, y: 0, width: 760, height: 36))
        XCTAssertEqual(lone.computeTrackCenterOffset(slotCount: 1, trackWidth: 290), 0)
        let tinyParent = NSView(frame: NSRect(x: 0, y: 0, width: 30, height: 30))
        let inTiny = CompactTabAddressBar(frame: NSRect(x: 0, y: 0, width: 760, height: 36))
        tinyParent.addSubview(inTiny)
        XCTAssertEqual(inTiny.computeTrackCenterOffset(slotCount: 1, trackWidth: 290), 0)
    }

    func testTrackCenterOffsetCentersSingleSlotOnParentMidX() {
        // Parent (container) midX = 500; bar frame midX = 100 + 380 = 480 -> offset +20.
        load([item("a", active: true)])
        XCTAssertEqual(bar.computeTrackCenterOffset(slotCount: 1, trackWidth: 290), 20, accuracy: 0.0001)
    }

    func testTrackCenterOffsetClampsToAvailableHalfTravel() {
        place(x: 600, width: 760)
        load([item("a", active: true)])
        // desired = 500 - 980 = -480; max half travel = floor((760 - 290) / 2) = 235.
        XCTAssertEqual(bar.computeTrackCenterOffset(slotCount: 1, trackWidth: 290), -235, accuracy: 0.0001)
    }

    func testTrackCenterOffsetClampsPositiveSideToo() {
        place(x: -400, width: 760)
        load([item("a", active: true)])
        // desired = 500 - (-400 + 380) = 520 -> clamped to +235.
        XCTAssertEqual(bar.computeTrackCenterOffset(slotCount: 1, trackWidth: 290), 235, accuracy: 0.0001)
    }

    // MARK: - hypothetical placeholder geometry (drop preview math)

    func testPlaceholderGeometryAllRegularNoActiveSplitsEvenly() {
        let items = [item("a"), item("b")]
        let first = bar.computeHypotheticalPlaceholderGeometry(totalSlots: 3, trackWidth: 600, insertionIndex: 0, visibleItems: items)
        let mid = bar.computeHypotheticalPlaceholderGeometry(totalSlots: 3, trackWidth: 600, insertionIndex: 1, visibleItems: items)
        let last = bar.computeHypotheticalPlaceholderGeometry(totalSlots: 3, trackWidth: 600, insertionIndex: 2, visibleItems: items)
        XCTAssertEqual(first.x, 0, accuracy: 0.0001)
        XCTAssertEqual(first.width, 200, accuracy: 0.0001)
        XCTAssertEqual(mid.x, 200, accuracy: 0.0001)
        XCTAssertEqual(last.x, 400, accuracy: 0.0001)
        XCTAssertEqual(last.width, 200, accuracy: 0.0001)
    }

    func testPlaceholderGeometryWithActiveTabUsesSafariSlotMetricsAndOnePtGaps() {
        let items = [item("a", active: true), item("b")]
        // 3 slots on 600 pt: interGaps = 2, rem = 598, equalW = 199, activeMin = floor(600/3) = 200 -> active=200, inactive=199.
        let at0 = bar.computeHypotheticalPlaceholderGeometry(totalSlots: 3, trackWidth: 600, insertionIndex: 0, visibleItems: items)
        let at1 = bar.computeHypotheticalPlaceholderGeometry(totalSlots: 3, trackWidth: 600, insertionIndex: 1, visibleItems: items)
        let at2 = bar.computeHypotheticalPlaceholderGeometry(totalSlots: 3, trackWidth: 600, insertionIndex: 2, visibleItems: items)
        XCTAssertEqual(at0.x, 0, accuracy: 0.0001)
        XCTAssertEqual(at0.width, 199, accuracy: 0.0001)
        XCTAssertEqual(at1.x, 201, accuracy: 0.0001)
        XCTAssertEqual(at1.width, 199, accuracy: 0.0001)
        XCTAssertEqual(at2.x, 401, accuracy: 0.0001)
    }

    func testPlaceholderGeometrySingleSlotTakesWholeTrack() {
        let g = bar.computeHypotheticalPlaceholderGeometry(totalSlots: 1, trackWidth: 290, insertionIndex: 0, visibleItems: [])
        XCTAssertEqual(g.x, 0)
        XCTAssertEqual(g.width, 290)
    }

    func testPlaceholderGeometryNarrowTrackStillCoversWidth() {
        let items = [item("a"), item("b")]
        let g = bar.computeHypotheticalPlaceholderGeometry(totalSlots: 3, trackWidth: 100, insertionIndex: 2, visibleItems: items)
        // No active tab: slots are exact thirds of the 100 pt track (no floor applied on this branch).
        XCTAssertEqual(g.x, 200.0 / 3.0, accuracy: 0.0001)
        XCTAssertEqual(g.width, 100.0 / 3.0, accuracy: 0.0001)
    }

    func testSlotMetricsMatchesExactSafariActiveReservationAcrossTabCountsAndWidths() {
        // Exact Safari 27.3 measurements (0.0 pt error):
        // 4 tabs @ 1200 (slot=797): active=265, inactive=176
        let m4 = CompactTabAddressBar.slotMetrics(trackWidth: 797, totalSlots: 4, inactivePinnedCount: 0, hasVisibleActive: true)
        XCTAssertEqual(m4.activeW, 265, accuracy: 0.0001)
        XCTAssertEqual(m4.eachOtherW, 176, accuracy: 0.0001)

        // 5 tabs @ 1200 (slot=797): active=265, inactive=132
        let m5 = CompactTabAddressBar.slotMetrics(trackWidth: 797, totalSlots: 5, inactivePinnedCount: 0, hasVisibleActive: true)
        XCTAssertEqual(m5.activeW, 265, accuracy: 0.0001)
        XCTAssertEqual(m5.eachOtherW, 132, accuracy: 0.0001)

        // 5 tabs @ 1440 (slot=1037): active=280, inactive=188
        let m5w1440 = CompactTabAddressBar.slotMetrics(trackWidth: 1037, totalSlots: 5, inactivePinnedCount: 0, hasVisibleActive: true)
        XCTAssertEqual(m5w1440.activeW, 280, accuracy: 0.0001)
        XCTAssertEqual(m5w1440.eachOtherW, 188, accuracy: 0.0001)

        // 10 tabs @ 1200 (slot=797): active=265, inactive=58
        let m10 = CompactTabAddressBar.slotMetrics(trackWidth: 797, totalSlots: 10, inactivePinnedCount: 0, hasVisibleActive: true)
        XCTAssertEqual(m10.activeW, 265, accuracy: 0.0001)
        XCTAssertEqual(m10.eachOtherW, 58, accuracy: 0.0001)

        let items = [item("a", active: true), item("b"), item("c")]
        let g = bar.computeHypotheticalPlaceholderGeometry(totalSlots: 4, trackWidth: 797, insertionIndex: 0, visibleItems: items)
        XCTAssertEqual(g.width, 176, accuracy: 0.0001)
    }

    func testPlaceholderGeometryPinnedMixMatchesDrawnSlotsWhenNotCrowded() {
        // Two regular tabs plus one pinned inactive tab in a roomy track: the hypothetical slot should
        // be the same width as a regular slot in the real layout (no pinned distortion).
        let items = [item("a", active: true), item("p", pinned: true), item("b")]
        let g = bar.computeHypotheticalPlaceholderGeometry(totalSlots: 4, trackWidth: 760, insertionIndex: 3, visibleItems: items)
        XCTAssertGreaterThan(g.width, 36)
    }

    // MARK: - drop hit testing

    func testDropHitTestOutsideHitZoneReturnsNil() {
        load([item("a", active: true)])
        let far = window.convertToScreen(NSRect(x: 0, y: 0, width: 1, height: 1)).origin
        XCTAssertNil(bar.dropHitTest(atScreenPoint: NSPoint(x: far.x - 500, y: far.y)))
    }

    func testDropHitTestOnEmptyTrackInsertsAtIndexZero() {
        load([])
        let p = screenPoint(forBarPoint: NSPoint(x: 10, y: 18))
        let hit = bar.dropHitTest(atScreenPoint: p)
        XCTAssertEqual(hit?.insertionIndex, 0)
    }

    func testDropHitTestOnRegularTrackMapsLeftHalfToFirstSlot() {
        load([item("a", active: true), item("b")])
        let p = screenPoint(forBarPoint: NSPoint(x: 120, y: 18))
        XCTAssertEqual(bar.dropHitTest(atScreenPoint: p)?.insertionIndex, 0)
    }

    func testDropHitTestAtTrailingEdgeInsertsAtEnd() {
        load([item("a", active: true), item("b")])
        let p = screenPoint(forBarPoint: NSPoint(x: 740, y: 18))
        XCTAssertEqual(bar.dropHitTest(atScreenPoint: p)?.insertionIndex, 2)
    }

    func testDropHitTestSlotRectHasTabInnerHeightAndPositiveWidth() {
        load([item("a", active: true), item("b")])
        let p = screenPoint(forBarPoint: NSPoint(x: 400, y: 18))
        guard let hit = bar.dropHitTest(atScreenPoint: p) else { return XCTFail("expected a drop target") }
        XCTAssertEqual(hit.slotRectInScreen.height, SafariMetrics.tabInnerHeight, accuracy: 0.0001)
        XCTAssertGreaterThanOrEqual(hit.slotRectInScreen.width, 40)
    }

    func testDropHitTestInsertionIndexIsClampedToVisibleCount() {
        load([item("a", active: true)])
        let p = screenPoint(forBarPoint: NSPoint(x: 759, y: 18))
        let hit = bar.dropHitTest(atScreenPoint: p)
        XCTAssertNotNil(hit)
        XCTAssertLessThanOrEqual(hit?.insertionIndex ?? 99, 1)
    }

    func testDropHitTestRegularTabsInsertionIndexMatchesPlaceholderSlots() {
        // Each sample point is the centre of the hypothetical slot for index k; the bar must report k.
        load([item("a", active: true), item("b"), item("c")])
        let fill = bar.computeFillWidth(forSlotCount: 4)
        let stride = fill / 4
        let originX = (bar.bounds.width - fill) * 0.5 + bar.computeTrackCenterOffset(slotCount: 4, trackWidth: fill)
        for k in 0..<3 {
            let x = originX + stride * (CGFloat(k) + 0.5)
            let hit = bar.dropHitTest(atScreenPoint: screenPoint(forBarPoint: NSPoint(x: x, y: 18)))
            XCTAssertEqual(hit?.insertionIndex, k, "centre of hypothetical slot \(k)")
        }
    }

    func testDropHitTestWithPinnedTabsSlotCentersMatchInsertionIndex() {
        // Regression for audit P05-2: pinned tabs are drawn at a fixed 36 pt. The hit test must agree
        // with where a placeholder would actually be laid out.
        load([item("a", active: true), item("p", pinned: true), item("b")])
        let total = 4
        _ = bar.computeFillWidth(forSlotCount: total)
        bar.updateExternalDropPlaceholder(tabID: "ext", insertionIndex: 1)
        spinRunLoop(0.4) // let the 0.28 s track-width animation finish before reading geometry
        container.layoutSubtreeIfNeeded()
        guard let actual = bar.resolvedDropSlotRectInScreen() else { return XCTFail("placeholder not laid out") }
        let actualCenter = NSPoint(x: actual.midX, y: actual.midY)
        bar.clearExternalTabDropPlaceholder(animated: false)
        spinRunLoop(0.4)
        container.layoutSubtreeIfNeeded()
        let hit = bar.dropHitTest(atScreenPoint: actualCenter)
        XCTAssertEqual(hit?.insertionIndex, 1)
    }

    /// For each insertion index k, places the external drop placeholder at k, reads the laid-out slot centre,
    /// then asks the bar which insertion index that point maps to. Returns the (expected, actual) mismatches.
    private func placeholderRoundTripMismatches(items: [TabPresentationItem]) -> [(expected: Int, actual: Int?)] {
        load(items)
        var mismatches: [(expected: Int, actual: Int?)] = []
        for k in 0...items.count {
            bar.updateExternalDropPlaceholder(tabID: "ext", insertionIndex: k)
            spinRunLoop(0.4)
            container.layoutSubtreeIfNeeded()
            guard let slot = bar.resolvedDropSlotRectInScreen() else {
                mismatches.append((k, nil))
                continue
            }
            let centre = NSPoint(x: slot.midX, y: slot.midY)
            bar.clearExternalTabDropPlaceholder(animated: false)
            spinRunLoop(0.4)
            container.layoutSubtreeIfNeeded()
            let actual = bar.dropHitTest(atScreenPoint: centre)?.insertionIndex
            if actual != k { mismatches.append((k, actual)) }
        }
        return mismatches
    }

    func testPlaceholderRoundTripRegularTabs() {
        let mismatches = placeholderRoundTripMismatches(items: [item("a", active: true), item("b"), item("c")])
        XCTAssertTrue(mismatches.isEmpty, "mismatches: \(mismatches)")
    }

    func testPlaceholderRoundTripActiveOnlyTab() {
        let mismatches = placeholderRoundTripMismatches(items: [item("a", active: true)])
        XCTAssertTrue(mismatches.isEmpty, "mismatches: \(mismatches)")
    }

    func testPlaceholderRoundTripActiveThenPinnedMatchesSlots() {
        // Audit P05-2 scenario: active tab plus one inactive pinned tab. Drop slots must round-trip.
        let mismatches = placeholderRoundTripMismatches(items: [item("a", active: true), item("p", pinned: true)])
        XCTAssertTrue(mismatches.isEmpty, "mismatches: \(mismatches)")
    
    }

    // MARK: - layout: pinned slots and track sizing

    /// Sum of the widths of the laid-out tab slots (inactive views + active pill) inside the track host.
    private func laidOutSlotWidthSum() -> (sum: CGFloat, trackWidth: CGFloat) {
        guard let host = bar.subviews.first(where: { String(describing: type(of: $0)) == "FlippedTrackHostView" }) else {
            return (0, 0)
        }
        let slotTypes: Set<String> = ["CompactInactiveTabView", "FlippedActivePillView"]
        let sum = host.subviews
            .filter { slotTypes.contains(String(describing: type(of: $0))) && !$0.isHidden }
            .reduce(CGFloat(0)) { $0 + $1.frame.width }
        return (sum, host.bounds.width)
    }

    func testTwoPinnedTabsFitInsideTrack() {
        load([item("a", active: true), item("p1", pinned: true), item("p2", pinned: true), item("b")])
        spinRunLoop(0.4)
        let (sum, track) = laidOutSlotWidthSum()
        XCTAssertGreaterThan(sum, 0)
        XCTAssertLessThanOrEqual(sum, track + 0.0001)
    }

    func testEighteenPinnedTabsOverflowTrackWidth() {
        // Regression for audit P05-3: 18 inactive pinned tabs (648 pt) plus an active tab in a 760 pt
        // track. The 120 pt regular floor forces the slots to 768 pt, which exceeds the track.
        var items = [item("a", active: true)]
        for i in 0..<18 { items.append(item("p\(i)", pinned: true)) }
        load(items)
        spinRunLoop(0.4)
        let (sum, track) = laidOutSlotWidthSum()
        XCTAssertLessThanOrEqual(sum, track + 0.0001)
    
    }

    func testFillWidthNeverExceedsTheTrackAvailableWidth() {
        var items = [item("a", active: true)]
        for i in 0..<40 { items.append(item("t\(i)")) }
        load(items)
        XCTAssertLessThanOrEqual(bar.computeFillWidth(), 760.0 + 0.0001)
    }

    func testScreenRectForUnknownTabFallsBackToActivePill() {
        load([item("a", active: true), item("b")])
        let fallback = bar.screenRectForTab(id: "does-not-exist")
        XCTAssertNotNil(fallback)
        XCTAssertEqual(fallback?.height ?? 0, SafariMetrics.tabInnerHeight, accuracy: 0.5)
    }

    func testScreenRectForInactiveTabIsAdjacentToActivePill() {
        load([item("a", active: true), item("b")])
        guard let active = bar.screenRectForTab(id: "a"), let inactive = bar.screenRectForTab(id: "b") else {
            return XCTFail("expected rects")
        }
        XCTAssertGreaterThan(inactive.minX, active.minX)
        XCTAssertEqual(inactive.minY, active.minY, accuracy: 0.5)
    }

    func testTabIDAtWindowPointFindsInactiveTabByItsScreenRect() {
        load([item("a", active: true), item("b")])
        guard let rect = bar.screenRectForTab(id: "b") else { return XCTFail("no rect") }
        let winPoint = window.convertPoint(fromScreen: NSPoint(x: rect.midX, y: rect.midY))
        XCTAssertEqual(bar.tabID(atWindowPoint: winPoint), "b")
    }

    func testTabIDAtWindowPointFindsActiveTab() {
        load([item("a", active: true), item("b")])
        guard let rect = bar.screenRectForTab(id: "a") else { return XCTFail("no rect") }
        let winPoint = window.convertPoint(fromScreen: NSPoint(x: rect.midX, y: rect.midY))
        XCTAssertEqual(bar.tabID(atWindowPoint: winPoint), "a")
    }

    func testTabIDAtWindowPointOutsideTrackIsNil() {
        load([item("a", active: true), item("b")])
        XCTAssertNil(bar.tabID(atWindowPoint: NSPoint(x: 1, y: 1)))
        XCTAssertFalse(bar.isPointInTabTrack(NSPoint(x: 1, y: 1)))
    }

    func testIsPointInTabTrackTrueInsideTrack() {
        load([item("a", active: true), item("b")])
        guard let rect = bar.screenRectForTab(id: "b") else { return XCTFail("no rect") }
        XCTAssertTrue(bar.isPointInTabTrack(window.convertPoint(fromScreen: NSPoint(x: rect.midX, y: rect.midY))))
    }

    // MARK: - update(items:) state

    func testUpdateWithDifferentActiveTabKeepsTrackConsistent() {
        load([item("a", active: true), item("b")])
        let before = bar.computeFillWidth()
        load([item("a"), item("b", active: true)])
        XCTAssertEqual(bar.computeFillWidth(), before, accuracy: 0.0001)
    }

    func testUpdateWithEmptyItemsClearsHitTargets() {
        load([item("a", active: true), item("b")])
        guard let rect = bar.screenRectForTab(id: "b") else { return XCTFail("no rect") }
        load([])
        XCTAssertEqual(bar.effectiveSlotCount, 1)
        let winPoint = window.convertPoint(fromScreen: NSPoint(x: rect.midX, y: rect.midY))
        XCTAssertNil(bar.tabID(atWindowPoint: winPoint))
    }

    func testUpdateAddsExternalPlaceholderRectInScreenSpace() {
        load([item("a", active: true), item("b")])
        bar.updateExternalDropPlaceholder(tabID: "ext", insertionIndex: 2)
        let rect = bar.resolvedDropSlotRectInScreen()
        XCTAssertNotNil(rect)
        XCTAssertGreaterThan(rect?.width ?? 0, 10)
        bar.clearExternalTabDropPlaceholder(animated: false)
        XCTAssertNil(bar.resolvedDropSlotRectInScreen())
    }

    func testUpdateExternalPlaceholderClampsIndexToVisibleCount() {
        load([item("a", active: true)])
        bar.updateExternalDropPlaceholder(tabID: "ext", insertionIndex: 99)
        XCTAssertEqual(bar.effectiveSlotCount, 2)
        bar.updateExternalDropPlaceholder(tabID: "ext", insertionIndex: -5)
        XCTAssertEqual(bar.effectiveSlotCount, 2)
    }

    func testHiddenTearOffTabIsRemovedFromDisplayedSlots() {
        load([item("a", active: true), item("b"), item("c")])
        bar.setTearOffHiddenTab(id: "b", animated: false)
        XCTAssertEqual(bar.effectiveSlotCount, 2)
        bar.setTearOffHiddenTab(id: nil, animated: false)
        XCTAssertEqual(bar.effectiveSlotCount, 3)
    }

    func testSingleAddressOnlyModeShowsOnlyActiveTabInSlots() {
        bar.singleAddressOnlyMode = true
        load([item("a"), item("b", active: true), item("c")])
        XCTAssertEqual(bar.effectiveSlotCount, 1)
        XCTAssertEqual(bar.displayedItems.map(\.id), ["b"])
    }


    func testSettingSameSidebarStateDoesNotRelayout() {
        load([item("a", active: true)])
        let before = bar.computeFillWidth()
        bar.isSidebarOpen = false
        XCTAssertEqual(bar.computeFillWidth(), before)
        bar.isSidebarOpen = true
        XCTAssertEqual(bar.computeFillWidth(), SafariMetrics.activePillSingleTabSidebarWidth)
        bar.isSidebarOpen = false
    }

    func testFocusRingRemainsHiddenDuringTabAnimationAndDelaysTransitionAfterCompletion() {
        load([item("a", active: true)])
        bar.beginExternalAnimation()
        bar.focusAddressBar()

        XCTAssertTrue(bar.isDeferringFocusRingForTesting)
        XCTAssertEqual(bar.focusRingModelOpacityForTesting, 0.0, accuracy: 0.001)
        XCTAssertNil(bar.focusRingScheduledDelayForTesting)

        bar.endExternalAnimation()
        XCTAssertFalse(bar.isDeferringFocusRingForTesting)
        XCTAssertEqual(bar.focusRingModelOpacityForTesting, 1.0, accuracy: 0.001)
        guard let scheduledDelay = bar.focusRingScheduledDelayForTesting else {
            return XCTFail("Expected delayed safariFocusRing animation after tab animation completion")
        }
        XCTAssertGreaterThan(scheduledDelay, 0.06)
        XCTAssertLessThanOrEqual(scheduledDelay, 0.16)
    }

    func testStartingNewTabAnimationCancelsPendingDelayedFocusRing() {
        load([item("a", active: true)])
        bar.beginExternalAnimation()
        bar.focusAddressBar()
        bar.endExternalAnimation()
        XCTAssertNotNil(bar.focusRingScheduledDelayForTesting)

        bar.beginExternalAnimation()
        XCTAssertEqual(bar.focusRingModelOpacityForTesting, 0.0, accuracy: 0.001)
        XCTAssertNil(bar.focusRingScheduledDelayForTesting)
        bar.endExternalAnimation()
    }

    func testOffscreenAnimatedUpdateNeverLeavesStuckFocusRingDeferral() {
        load([item("a", active: true)])
        bar.update(items: [item("a"), item("b", active: true)], animated: true)
        XCTAssertFalse(bar.isDeferringFocusRingForTesting)
        bar.focusAddressBar()
        XCTAssertEqual(bar.focusRingModelOpacityForTesting, 1.0, accuracy: 0.001)
        XCTAssertNotNil(bar.focusRingScheduledDelayForTesting)
    }

    func testLayoutAndTitlePassesDoNotClobberDelayedFocusRingContractionAfterTabAnimation() {
        load([item("a", active: true)])
        bar.beginExternalAnimation()
        // Simulate width change during animation hold (e.g. sidebar slide / tab strip resize)
        container.frame = NSRect(x: 0, y: 0, width: 940, height: 52)
        bar.frame = container.bounds
        bar.focusAddressBar()

        // Completion of tab animation runs layoutSubtreeIfNeeded() inside endFocusRingDeferral(),
        // followed by flushDeferredFocusRingIfReady() AND subsequent non-animated update/layout passes.
        bar.endExternalAnimation()
        XCTAssertTrue(bar.hasActiveFocusRingAnimationForTesting, "catch-up layout inside endFocusRingDeferral must not skip the delayed focus ring animation")
        guard let delayAfterEnd = bar.focusRingScheduledDelayForTesting else {
            return XCTFail("Expected delayed safariFocusRing animation")
        }
        XCTAssertGreaterThan(delayAfterEnd, 0.06)

        // Subsequent non-animated layout and title/loading item updates during the 0.12s delay + 0.22s contraction
        // must preserve the in-flight animation rather than calling removeAnimation and snapping solid!
        bar.needsLayout = true
        bar.layoutSubtreeIfNeeded()
        bar.update(items: [TabPresentationItem(id: "a", title: "New Tab", url: nil, favicon: nil, isLoading: false, progress: 0.0, isActive: true)], animated: false)

        XCTAssertTrue(bar.hasActiveFocusRingAnimationForTesting, "routine layout/update passes must never cancel an in-flight focus halo contraction")
        XCTAssertNotNil(bar.focusRingScheduledDelayForTesting)
    }

    func testClosingRightmostActiveTabPromotesNeighborCleanly() {
        load([
            item("a", active: false, url: "https://apple.com", title: "Apple"),
            item("b", active: false, url: "https://github.com", title: "GitHub"),
            item("c", active: true, url: "https://youtube.com", title: "YouTube")
        ])
        let baseSubviewCount = bar.subviews.count
        bar.update(items: [
            item("a", active: false, url: "https://apple.com", title: "Apple"),
            item("b", active: true, url: "https://github.com", title: "GitHub")
        ], animated: true)
        container.layoutSubtreeIfNeeded()
        XCTAssertEqual(bar.subviews.count, baseSubviewCount, "offscreen close must not leave orphaned ghost views")
        XCTAssertGreaterThan(bar.activePillAnchorView.frame.width, 150.0)
        XCTAssertGreaterThan(bar.activePillAnchorView.frame.minX, 150.0, "promoted 2nd tab must occupy right slot of 2-tab bar")
    }

    func testActiveTabLabelPositionStaysStaticAndClipsOnHover() {
        load([
            item("a", active: true, url: "https://www.youtube.com/watch?v=dQw4w9WgXcQ", title: "A Very Long Video Title That Reaches Hover Controls"),
            item("b", active: false, url: "https://github.com", title: "GitHub"),
            item("c", active: false, url: "https://apple.com", title: "Apple"),
            item("d", active: false, url: "https://webkit.org", title: "WebKit")
        ])

        let rest = bar.setActiveHoverForTesting(false)
        let hovered = bar.setActiveHoverForTesting(true)

        XCTAssertEqual(hovered.labelFrameInPill.minX, rest.labelFrameInPill.minX, accuracy: 0.5,
                       "active tab label X must remain static on hover")
        XCTAssertEqual(hovered.labelFrameInPill.width, rest.labelFrameInPill.width, accuracy: 0.5,
                       "active tab label width must remain static on hover")
        XCTAssertGreaterThan(hovered.clipFrameInPill.minX, rest.clipFrameInPill.minX,
                             "clip rect must inset on the left for the hover close button")
        XCTAssertLessThan(hovered.clipFrameInPill.maxX, rest.clipFrameInPill.maxX,
                          "clip rect must inset on the right for the hover reload button")
    }

    func testHoverCloseButtonNeverCoversFaviconOfLongTitle() {
        load([
            item("a", active: true, url: "https://averyveryverylongsubdomainname.some-long-example-domain.com/", title: "Long"),
            item("b", active: false, url: "https://github.com", title: "GitHub"),
            item("c", active: false, url: "https://apple.com", title: "Apple"),
            item("d", active: false, url: "https://webkit.org", title: "WebKit")
        ])

        let hovered = bar.setActiveHoverForTesting(true)
        // Favicon + title must be laid out inside the area the hover close / reload buttons leave free (and truncate
        // there), never start under the close button and get sliced by the clip.
        XCTAssertGreaterThanOrEqual(hovered.labelFrameInPill.minX, hovered.clipFrameInPill.minX - 0.5)
        XCTAssertLessThanOrEqual(hovered.labelFrameInPill.maxX, hovered.clipFrameInPill.maxX + 0.5)
        _ = bar.setActiveHoverForTesting(false)
    }

    func testCrowdedRegularTabsReserveActiveMinimumAndSplitInactiveEqually() {
        load([
            item("a", active: true, url: "https://youtube.com", title: "YouTube"),
            item("b", active: false, url: "https://github.com", title: "GitHub"),
            item("c", active: false, url: "https://apple.com", title: "Apple"),
            item("d", active: false, url: "https://webkit.org", title: "WebKit")
        ])
        // Exact Safari 27.3 4-tab layout on 760 pt track: active = floor(760/3) = 253 pt,
        // 3 inactive tabs split (760 - 3 - 253)/3 = 168 pt each.
        let activeSlotW = bar.activePillAnchorView.frame.width + SafariMetrics.tabInnerInset * 2.0
        XCTAssertEqual(activeSlotW, 253.0, accuracy: 1.0, "active tab must reserve floor(slotW/3) when crowded")
        let inactiveViews: [NSView] = uiPrivate(bar!, "inactiveTabViews") ?? []
        XCTAssertEqual(inactiveViews.count, 3)
        for v in inactiveViews {
            XCTAssertEqual(v.frame.width, 168.0, accuracy: 1.0, "every inactive tab must share remaining width evenly")
        }
    }

    func testTabSwitchDuringActiveLayoutAnimationRebuildsInactiveViewsWithoutStaleLabels() {
        load([
            item("tab-x", active: true, url: "https://x.com/user", title: "X Profile"),
            item("tab-start", active: false, url: "safarium://start", title: "Start Page")
        ])
        bar.beginExternalAnimation()
        defer { bar.endExternalAnimation() }

        bar.update(items: [
            item("tab-x", active: false, url: "https://x.com/user", title: "X Profile"),
            item("tab-start", active: true, url: "safarium://start", title: "Start Page")
        ], animated: nil)

        let inactiveViews: [NSView] = uiPrivate(bar!, "inactiveTabViews") ?? []
        XCTAssertEqual(inactiveViews.count, 1)
        let inactiveID: String? = inactiveViews.first.flatMap { uiPrivate($0, "tabID") }
        let inactiveTitle: String? = inactiveViews.first.flatMap { uiPrivate($0, "title") }
        XCTAssertEqual(inactiveID, "tab-x", "Demoted tab must own the inactive slot, never the newly-activated tab")
        XCTAssertEqual(inactiveTitle, "X Profile", "Demoted tab must display its own title, never a stale duplicate")
    }

    func testAddressBarPopoverDoubleDismissDoesNotLeakInvisibleMissionControlWindow() {
        let pop = AddressBarPopoverController()
        let hostWin = NSWindow(contentRect: NSRect(x: 100, y: 100, width: 900, height: 600),
                               styleMask: [.titled, .closable, .resizable],
                               backing: .buffered, defer: false)
        let anchor = NSView(frame: NSRect(x: 200, y: 540, width: 400, height: 32))
        hostWin.contentView?.addSubview(anchor)
        pop.show(
            below: anchor,
            in: hostWin,
            query: "",
            isDark: false,
            recentGroups: [],
            openTabs: [],
            activeDomain: ""
        )
        let panel: NSPanel? = uiPrivate(pop, "panel")
        XCTAssertNotNil(panel)
        if let panel {
            XCTAssertTrue(panel.collectionBehavior.contains(.transient), "Popover panel must be .transient so Mission Control ignores it")
            XCTAssertTrue(panel.collectionBehavior.contains(.ignoresCycle), "Popover panel must be .ignoresCycle")
            XCTAssertTrue(panel.isExcludedFromWindowsMenu, "Popover panel must be excluded from Windows menu")
        }
        pop.close(animated: true)
        pop.close(animated: true)
        // Poll instead of a fixed 0.3 s sleep: the close animation finishes later on loaded CI runners.
        let deadline = Date().addingTimeInterval(3.0)
        while (panel?.isVisible ?? false) && Date() < deadline {
            RunLoop.main.run(until: Date().addingTimeInterval(0.02))
        }
        XCTAssertFalse(panel?.isVisible ?? true, "Double animated close must still orderOut the panel cleanly")
    }

    func testExplicitReloadShowsLoadingUIImmediatelyWithoutGraceDelay() throws {
        let url = URL(string: "https://example.com")!
        bar.update(items: [
            TabPresentationItem(id: "t1", title: "Example", url: url, favicon: nil, isLoading: false, progress: 1.0, isActive: true)
        ], animated: false)
        container.layoutSubtreeIfNeeded()

        let progressHost: NSView = try XCTUnwrap(uiPrivate(bar!, "progressBarHostView"))
        let pageMenuButton: NSButton = try XCTUnwrap(uiPrivate(bar!, "pageMenuButton"))
        let hoverReloadButton: NSButton = try XCTUnwrap(uiPrivate(bar!, "hoverReloadButton"))

        XCTAssertTrue(progressHost.isHidden)
        XCTAssertEqual(pageMenuButton.toolTip, "Page Menu")

        // Non-reload navigation keeps the 140 ms grace delay so fast/BFCache transitions don't flash.
        bar.update(items: [
            TabPresentationItem(id: "t2", title: "Next", url: URL(string: "https://apple.com")!, favicon: nil, isLoading: true, progress: 0.0, isActive: true)
        ], animated: false)
        XCTAssertTrue(progressHost.isHidden, "Non-reload navigation must defer loading bar via grace delay")
        XCTAssertEqual(pageMenuButton.toolTip, "Page Menu")

        // Reset to idle state, then simulate an explicit user reload.
        bar.update(items: [
            TabPresentationItem(id: "t1", title: "Example", url: url, favicon: nil, isLoading: false, progress: 1.0, isActive: true)
        ], animated: false)
        bar.beginImmediateReloadFeedback(forTabID: "t1")
        bar.update(items: [
            TabPresentationItem(id: "t1", title: "Example", url: url, favicon: nil, isLoading: true, progress: 0.0, isActive: true)
        ], animated: false)

        XCTAssertFalse(progressHost.isHidden, "Explicit reload must show progress bar immediately with zero grace delay")
        XCTAssertEqual(progressHost.alphaValue, 1.0, accuracy: 0.01)
        XCTAssertFalse(pageMenuButton.isHidden)
        XCTAssertEqual(pageMenuButton.toolTip, "Page Menu")
        XCTAssertFalse(hoverReloadButton.isHidden)
        XCTAssertEqual(hoverReloadButton.toolTip, "Stop Loading")
    }

    func testWindowControllerReloadActiveTabShowsTabLoadingStatusImmediately() throws {
        let engine = MockBrowserEngine()
        let wc = SafariWindowController(engine: engine)
        let win = try XCTUnwrap(wc.window)
        defer { win.close() }
        win.setContentSize(NSSize(width: 960, height: 680))
        wc.openInitialTabsIfNeeded()
        wc.openURLInActiveOrNewTab(URL(string: "https://example.com")!)

        let allTabs: [BrowserTabEngine] = try XCTUnwrap(uiPrivate(wc, "tabs"))
        let activeIdx: Int = try XCTUnwrap(uiPrivate(wc, "activeTabIndex"))
        let tab = allTabs[activeIdx]
        let deadline = Date().addingTimeInterval(2.0)
        while tab.isLoading && Date() < deadline {
            RunLoop.main.run(until: Date().addingTimeInterval(0.02))
        }
        XCTAssertFalse(tab.isLoading)

        let bar: CompactTabAddressBar = try XCTUnwrap(uiPrivate(wc, "tabAddressBar"))
        let progressHost: NSView = try XCTUnwrap(uiPrivate(bar, "progressBarHostView"))
        let pageMenuButton: NSButton = try XCTUnwrap(uiPrivate(bar, "pageMenuButton"))
        let hoverReloadButton: NSButton = try XCTUnwrap(uiPrivate(bar, "hoverReloadButton"))

        wc.reloadActiveTab()

        XCTAssertTrue(tab.isLoading)
        XCTAssertFalse(progressHost.isHidden, "reloadActiveTab() must immediately show the loading bar on the active tab")
        XCTAssertFalse(pageMenuButton.isHidden)
        XCTAssertEqual(pageMenuButton.toolTip, "Page Menu")
        XCTAssertFalse(hoverReloadButton.isHidden)
        XCTAssertEqual(hoverReloadButton.toolTip, "Stop Loading")
    }

    func testSwitchingBackToMidLoadTabResumesProgressImmediatelyWithoutResettingToZero() throws {
        let urlA = URL(string: "https://example.com")!
        let urlB = URL(string: "https://apple.com")!
        bar.update(items: [
            TabPresentationItem(id: "t1", title: "Example", url: urlA, favicon: nil, isLoading: true, progress: 0.55, isActive: true),
            TabPresentationItem(id: "t2", title: "Apple", url: urlB, favicon: nil, isLoading: false, progress: 1.0, isActive: false)
        ], animated: false)
        container.layoutSubtreeIfNeeded()

        // Switch away to idle tab t2.
        bar.update(items: [
            TabPresentationItem(id: "t1", title: "Example", url: urlA, favicon: nil, isLoading: true, progress: 0.55, isActive: false),
            TabPresentationItem(id: "t2", title: "Apple", url: urlB, favicon: nil, isLoading: false, progress: 1.0, isActive: true)
        ], animated: false)
        let progressHost: NSView = try XCTUnwrap(uiPrivate(bar!, "progressBarHostView"))
        XCTAssertTrue(progressHost.isHidden)

        // Switch back to t1 while it has advanced to 0.72 in the background.
        bar.update(items: [
            TabPresentationItem(id: "t1", title: "Example", url: urlA, favicon: nil, isLoading: true, progress: 0.72, isActive: true),
            TabPresentationItem(id: "t2", title: "Apple", url: urlB, favicon: nil, isLoading: false, progress: 1.0, isActive: false)
        ], animated: false)

        let displayedProgress: Double = try XCTUnwrap(uiPrivate(bar!, "displayedProgress"))
        let hoverReloadButton: NSButton = try XCTUnwrap(uiPrivate(bar!, "hoverReloadButton"))
        XCTAssertFalse(progressHost.isHidden, "Switching back to a mid-load tab must keep the progress bar visible immediately")
        XCTAssertEqual(progressHost.alphaValue, 1.0, accuracy: 0.01)
        XCTAssertEqual(displayedProgress, 0.72, accuracy: 0.01, "Progress bar must resume at the tab's live background progress instead of restarting from 0")
        XCTAssertEqual(hoverReloadButton.toolTip, "Stop Loading")
    }

    func testUnfocusedWindowUsesTranslucentLiftedPillWithoutOpaqueFill() throws {
        load([item("a", active: true), item("b")])
        let unwrappedBar = try XCTUnwrap(bar)
        let glassHost: NSView = try XCTUnwrap(uiPrivate(unwrappedBar, "activePillGlassHost"))
        let surface: NSView = try XCTUnwrap(uiPrivate(unwrappedBar, "activePillSurfaceView"))

        for theme in [AdaptiveChromeTheme.defaultLight, AdaptiveChromeTheme.defaultDark] {
            bar.apply(theme: theme, animated: false)
            bar.setWindowFocused(false)
            XCTAssertFalse(bar.isWindowFocused)
            XCTAssertTrue(glassHost.isHidden, "unfocused window must hide NSGlassEffectView so Tahoe never renders an inverted dark-gray pill")
            let bg = try XCTUnwrap(surface.layer?.backgroundColor)
            let srgb = try XCTUnwrap(NSColor(cgColor: bg)?.usingColorSpace(.sRGB))
            XCTAssertGreaterThan(srgb.alphaComponent, 0.05)
            XCTAssertLessThan(srgb.alphaComponent, 0.60, "unfocused active pill must be translucent, never opaque")
            XCTAssertGreaterThan(srgb.redComponent, 0.95)
            XCTAssertEqual(surface.layer?.borderWidth ?? 0, 0.5, accuracy: 0.01)

            bar.setWindowFocused(true)
            XCTAssertFalse(glassHost.isHidden)
        }
    }

    func testSingleTabCompactModeShowsOuterTrackAndNestedInnerPill() throws {
        load([item("a", active: true, url: "https://www.youtube.com", title: "YouTube")])
        let unwrappedBar = try XCTUnwrap(bar)
        let trackBg: NSView = try XCTUnwrap(uiPrivate(unwrappedBar, "trackBgView"))
        let glassHost: NSView = try XCTUnwrap(uiPrivate(unwrappedBar, "activePillGlassHost"))
        let surface: NSView = try XCTUnwrap(uiPrivate(unwrappedBar, "activePillSurfaceView"))
        let sdrOutline: NSView = try XCTUnwrap(uiPrivate(unwrappedBar, "activePillSDROutlineView"))

        bar.apply(theme: .defaultLight, animated: false)
        bar.setWindowFocused(true)
        XCTAssertFalse(trackBg.isHidden, "Single-tab Compact mode must show the outer 36pt rounded track capsule (double-pill Safari look)")
        XCTAssertEqual(surface.frame.height, SafariMetrics.tabInnerHeight, accuracy: 0.1, "Single-tab Compact inner pill must be inset 3pt to 30pt height")
        XCTAssertEqual(surface.frame.minY, SafariMetrics.tabInnerInset, accuracy: 0.1)
        XCTAssertFalse(glassHost.isHidden, "Single-tab pill must render its native Liquid Glass host")
        XCTAssertFalse(sdrOutline.isHidden, "Single-tab inner pill must render a crisp hairline outline in light mode")
        let bgAlpha = surface.layer?.backgroundColor.flatMap { NSColor(cgColor: $0)?.alphaComponent } ?? 0
        XCTAssertLessThan(bgAlpha, 0.05, "Single-tab pill must not paint an opaque slab over Liquid Glass")
        let pageMenu: NSView = try XCTUnwrap(uiPrivate(unwrappedBar, "pageMenuButton"))
        let reload: NSView = try XCTUnwrap(uiPrivate(unwrappedBar, "hoverReloadButton"))
        let compactMenuFrame = pageMenu.frame
        let compactReloadFrame = reload.frame

        // Separate/Vertical standalone address bar still hides the outer tab track and uses full 36pt height.
        bar.singleAddressOnlyMode = true
        container.layoutSubtreeIfNeeded()
        XCTAssertTrue(trackBg.isHidden, "Standalone address bar mode must hide the multi-tab outer track")
        XCTAssertEqual(surface.frame.height, SafariMetrics.tabPillHeight, accuracy: 0.1)
        XCTAssertEqual(pageMenu.frame.minX, 11, accuracy: 0.5)
        XCTAssertEqual(reload.frame.maxX, surface.bounds.maxX - 11, accuracy: 0.5)

        // Switching back to Compact multi-tab mode restores the outer track and nested inner pill.
        bar.singleAddressOnlyMode = false
        container.layoutSubtreeIfNeeded()
        XCTAssertEqual(pageMenu.frame, compactMenuFrame)
        XCTAssertEqual(reload.frame, compactReloadFrame)
        load([item("a", active: true), item("b")])
        XCTAssertFalse(trackBg.isHidden, "Multi-tab mode must show the outer recessed track")
    }

    func testActiveTabDisplaysCleanDomainEvenWhenAlwaysShowTabTitlesEnabled() throws {
        let prev = BrowserSettings.shared.alwaysShowWebsiteTitles
        BrowserSettings.shared.set(true, forKey: BrowserSettings.Key.alwaysShowTabTitles)
        defer { BrowserSettings.shared.set(prev, forKey: BrowserSettings.Key.alwaysShowTabTitles) }

        load([
            item("yt", active: false, url: "https://www.youtube.com/watch?v=123", title: "YouTube"),
            item("gg", active: true, url: "https://www.google.com/", title: "Google")
        ])

        let unwrappedBar = try XCTUnwrap(bar)
        let activeLabel: NSTextField = try XCTUnwrap(uiPrivate(unwrappedBar, "activeDisplayLabel"))
        XCTAssertEqual(activeLabel.stringValue, "google.com", "Active tab in Compact mode must display the clean domain, not the page title")

        let inactiveViews: [NSView] = uiPrivate(unwrappedBar, "inactiveTabViews") ?? []
        let inactiveTitle: String? = inactiveViews.first.flatMap { uiPrivate($0, "title") }
        XCTAssertEqual(inactiveTitle, "YouTube", "Inactive tabs must continue displaying the page title")
    }

    func testCompactTabTypographyUsesRegularWeight() throws {
        load([item("a", active: true, url: "https://www.google.com/", title: "Google")])
        bar.apply(theme: .defaultLight, animated: false)
        let unwrappedBar = try XCTUnwrap(bar)
        let activeLabel: NSTextField = try XCTUnwrap(uiPrivate(unwrappedBar, "activeDisplayLabel"))
        let addressField: NSTextField = try XCTUnwrap(uiPrivate(unwrappedBar, "addressTextField"))

        let expectedFont = NSFont.systemFont(ofSize: 13.0, weight: .regular)
        XCTAssertEqual(activeLabel.font?.pointSize ?? 0, 13.0, accuracy: 0.01)
        XCTAssertEqual(activeLabel.font?.fontName, expectedFont.fontName, "Active tab label must use SF Pro Regular 13pt")
        XCTAssertEqual(addressField.font?.fontName, expectedFont.fontName, "Address field must use SF Pro Regular 13pt")
    }

    func testPlainTabSwitchAnimatesOverlaysAndCleansUpOnCompletionAndInterruption() throws {
        let prevReduce = MotionPreference.overrideForTesting
        MotionPreference.overrideForTesting = false
        defer { MotionPreference.overrideForTesting = prevReduce }

        // Ensure window is visible offscreen so real animated transition path executes.
        window.setFrameOrigin(NSPoint(x: -30000, y: -30000))
        window.orderBack(nil)

        let t1 = item("t1", active: true, url: "https://www.reddit.com/", title: "Reddit")
        let t2 = item("t2", active: false, url: "https://github.com/ElfariaKensington/Safarium", title: "ElfariaKensington/Safarium")
        let t3 = item("t3", active: false, url: "https://www.youtube.com/watch?v=1", title: "YouTube")
        bar.update(items: [t1, t2, t3], animated: false)
        container.layoutSubtreeIfNeeded()

        let unwrappedBar = try XCTUnwrap(bar)
        let clipView: NSView = try XCTUnwrap(uiPrivate(unwrappedBar, "centeredTitleClipView"))
        let pageMenu: NSView = try XCTUnwrap(uiPrivate(unwrappedBar, "pageMenuButton"))

        // Switch t1 -> t3 animated: cross-dissolve overlays spawn and active pill real content hides during glide.
        bar.update(items: [
            item("t1", active: false, url: "https://www.reddit.com/", title: "Reddit"),
            item("t2", active: false, url: "https://github.com/ElfariaKensington/Safarium", title: "ElfariaKensington/Safarium"),
            item("t3", active: true, url: "https://www.youtube.com/watch?v=1", title: "YouTube")
        ], animated: nil)
        let midOverlays: [NSView] = uiPrivate(unwrappedBar, "transientTabSwitchViews") ?? []
        XCTAssertGreaterThanOrEqual(midOverlays.count, 2, "Tab switch must animate in-place content overlays")
        XCTAssertEqual(clipView.alphaValue, 0.0, accuracy: 0.01, "Real active title must stay hidden while gliding glass pill travels")

        // Wait for the 250ms transition to finish and verify clean atomic handoff.
        let deadline = Date().addingTimeInterval(0.45)
        while Date() < deadline {
            RunLoop.current.run(mode: .default, before: Date().addingTimeInterval(0.02))
        }
        let postOverlays: [NSView] = uiPrivate(unwrappedBar, "transientTabSwitchViews") ?? []
        XCTAssertTrue(postOverlays.isEmpty, "Transient tab-switch overlays must be removed on completion")
        XCTAssertEqual(clipView.alphaValue, 1.0, accuracy: 0.01, "Active title must be restored to full opacity after handoff")
        XCTAssertEqual(pageMenu.alphaValue, 1.0, accuracy: 0.01, "Page menu button must be restored to full opacity after handoff")

        // Rapid mid-flight interruption followed by focusAddressBar must leave zero leaked overlays or stuck alpha=0.
        bar.update(items: [
            item("t1", active: true, url: "https://www.reddit.com/", title: "Reddit"),
            item("t2", active: false, url: "https://github.com/ElfariaKensington/Safarium", title: "ElfariaKensington/Safarium"),
            item("t3", active: false, url: "https://www.youtube.com/watch?v=1", title: "YouTube")
        ], animated: nil)
        bar.update(items: [
            item("t1", active: false, url: "https://www.reddit.com/", title: "Reddit"),
            item("t2", active: true, url: "https://github.com/ElfariaKensington/Safarium", title: "ElfariaKensington/Safarium"),
            item("t3", active: false, url: "https://www.youtube.com/watch?v=1", title: "YouTube")
        ], animated: nil)
        bar.focusAddressBar()
        let interruptedOverlays: [NSView] = uiPrivate(unwrappedBar, "transientTabSwitchViews") ?? []
        XCTAssertTrue(interruptedOverlays.isEmpty, "Focusing address bar mid-switch must cancel transient overlays immediately")
        XCTAssertEqual(clipView.alphaValue, 1.0, accuracy: 0.01)
        XCTAssertEqual(pageMenu.alphaValue, 1.0, accuracy: 0.01)
    }

    func testFocusedDarkThemeActivePillStaysVisiblyElevatedOverDarkTrack() throws {
        load([
            item("a", active: false, url: "https://dark1.example.com", title: "Dark One"),
            item("b", active: false, url: "https://dark2.example.com", title: "Dark Two"),
            item("c", active: true, url: "https://dark3.example.com", title: "Dark Three")
        ])
        bar.setWindowFocused(true)
        let darkOlive = AdaptiveChromeTheme(
            sampledColor: NSColor(srgbRed: 0.14, green: 0.15, blue: 0.07, alpha: 1.0),
            relativeLuminance: 0.02,
            prefersLightInk: true
        )
        bar.apply(theme: darkOlive, animated: false)
        let unwrappedBar = try XCTUnwrap(bar)
        let activePill: NSView = try XCTUnwrap(uiPrivate(unwrappedBar, "activePillSurfaceView"))
        let layer = try XCTUnwrap(activePill.layer)
        XCTAssertGreaterThan(layer.borderWidth, 0.0, "Focused dark multi-tab active pill needs a visible rim")
        XCTAssertGreaterThan(layer.shadowOpacity, 0.0, "Focused dark multi-tab active pill needs subtle elevation shadow")
        if let bg = layer.backgroundColor, let nsBg = NSColor(cgColor: bg)?.usingColorSpace(.sRGB) {
            XCTAssertGreaterThan(nsBg.alphaComponent, 0.05, "Focused dark multi-tab active pill needs a lifted translucent fill")
        } else {
            XCTFail("Expected non-clear lifted backgroundColor on focused dark active pill")
        }

        // Private Browsing on a dark website must also stay clearly brighter than the ~0.16 dark track.
        bar.isPrivateMode = true
        bar.apply(theme: darkOlive, animated: false)
        XCTAssertGreaterThan(layer.borderWidth, 0.0, "Private dark active pill needs a crisp rim")
        if let privBg = layer.backgroundColor, let nsPriv = NSColor(cgColor: privBg)?.usingColorSpace(.sRGB) {
            XCTAssertGreaterThan(nsPriv.redComponent, 0.28, "Private dark active pill must be clearly lighter than the dark tab track")
            XCTAssertGreaterThan(nsPriv.greenComponent, 0.28)
            XCTAssertGreaterThan(nsPriv.blueComponent, 0.28)
        } else {
            XCTFail("Expected lifted charcoal backgroundColor on Private dark active pill")
        }
    }

    func testResolveInlineCompletionSelectsPrefixSuffixAndHandlesNonPrefix() {
        let prefix = CompactTabAddressBar.resolveInlineCompletion(
            typedQuery: "goo",
            suggestionText: "google ai studio",
            allowReplaceNonPrefix: true
        )
        XCTAssertEqual(prefix?.displayText, "google ai studio")
        XCTAssertEqual(prefix?.selectedRange, NSRange(location: 3, length: 13))

        let casePreserving = CompactTabAddressBar.resolveInlineCompletion(
            typedQuery: "goo",
            suggestionText: "Google stitch",
            allowReplaceNonPrefix: true
        )
        XCTAssertEqual(casePreserving?.displayText, "google stitch")
        XCTAssertEqual(casePreserving?.selectedRange, NSRange(location: 3, length: 10))

        // Auto-selection (typing) must not clobber typed text with a non-prefix URL.
        let nonPrefixAuto = CompactTabAddressBar.resolveInlineCompletion(
            typedQuery: "goo",
            suggestionText: "gemini.google.com/app",
            allowReplaceNonPrefix: false
        )
        XCTAssertNil(nonPrefixAuto)

        // Explicit highlight (arrow key / hover) previews the full non-prefix URL.
        let nonPrefixExplicit = CompactTabAddressBar.resolveInlineCompletion(
            typedQuery: "goo",
            suggestionText: "gemini.google.com/app",
            allowReplaceNonPrefix: true
        )
        XCTAssertEqual(nonPrefixExplicit?.displayText, "gemini.google.com/app")
        XCTAssertEqual(nonPrefixExplicit?.selectedRange, NSRange(location: 21, length: 0))
    }

    func testApplyHighlightedSuggestionAutofillsWithoutRequeryingAndRespectsBackspace() throws {
        load([item("a", active: true, url: "https://example.com", title: "Example")])
        bar.focusAddressBar()

        let unwrappedBar = try XCTUnwrap(bar)
        let field: NSTextField = try XCTUnwrap(uiPrivate(unwrappedBar, "addressTextField"))

        var emittedQueries: [String] = []
        bar.onAddressQueryChanged = { emittedQueries.append($0) }

        // Simulate typing "goo"
        field.stringValue = "goo"
        if let editor = field.currentEditor() as? NSTextView {
            editor.string = "goo"
            editor.selectedRange = NSRange(location: 3, length: 0)
        }
        bar.controlTextDidChange(Notification(name: NSControl.textDidChangeNotification, object: field))
        XCTAssertEqual(emittedQueries, ["goo"])

        // Highlighting "google ai studio" autofills "google ai studio" with "gle ai studio" selected,
        // without triggering a new query event.
        bar.applyHighlightedSuggestionCompletion("google ai studio", isExplicitSelection: true)
        XCTAssertEqual(field.stringValue, "google ai studio")
        XCTAssertEqual(emittedQueries, ["goo"], "Programmatic inline completion must not re-fire onAddressQueryChanged")
        if let editor = field.currentEditor() as? NSTextView {
            XCTAssertEqual(editor.selectedRange, NSRange(location: 3, length: 13))
        }

        // Pressing Backspace suppresses automatic Top Hit re-completion until user types forward again.
        if let editor = field.currentEditor() as? NSTextView {
            _ = bar.control(field, textView: editor, doCommandBy: #selector(NSResponder.deleteBackward(_:)))
            field.stringValue = "goo"
            editor.string = "goo"
            editor.selectedRange = NSRange(location: 3, length: 0)
            bar.controlTextDidChange(Notification(name: NSControl.textDidChangeNotification, object: field))
        }
        bar.applyHighlightedSuggestionCompletion("google.com", isExplicitSelection: false)
        XCTAssertEqual(field.stringValue, "goo", "Auto-completion must stay suppressed immediately after Backspace")

        // Explicit arrow selection still autofills even after Backspace.
        bar.applyHighlightedSuggestionCompletion("google.com", isExplicitSelection: true)
        XCTAssertEqual(field.stringValue, "google.com")
    }

    func testAddressTextFieldDisablesSystemAutoFillPopover() throws {
        load([item("start", active: true, url: "safarium://start", title: "Start Page")])
        bar.focusAddressBar()

        let unwrappedBar = try XCTUnwrap(bar)
        let field: NSTextField = try XCTUnwrap(uiPrivate(unwrappedBar, "addressTextField"))
        if #available(macOS 14.0, *) {
            XCTAssertEqual(field.contentType, .URL, "URL contentType prevents macOS SafariPlatformSupport OTP AutoFill from flashing SPRoundedWindow on empty new-tab focus")
        }
        if let editor = field.currentEditor() as? NSTextView {
            XCTAssertFalse(editor.isAutomaticTextCompletionEnabled)
            if #available(macOS 14.0, *) {
                XCTAssertEqual(editor.inlinePredictionType, .no)
            }
        }
    }
}
