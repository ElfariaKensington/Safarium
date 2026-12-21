import XCTest
import AppKit
import QuartzCore
@testable import Safarium

/// Tests for `HDRColorFactory` (accent and active-tab tints) and the pure helpers of
/// `ToolbarGlassView` (quintic falloff, glass profile, blur mask pixels).
@MainActor
final class HDRAndBackdropTests: HermeticTestCase {

    override func setUp() {
        super.setUp()
        _ = NSApplication.shared
    }

    private func srgb(_ c: NSColor) -> NSColor {
        c.usingColorSpace(.sRGB) ?? c
    }

    // MARK: HDRColorFactory.accentColor

    func testAccentColorKeepsRequestedAlpha() {
        XCTAssertEqual(HDRColorFactory.accentColor(for: nil, alpha: 0.5).alphaComponent, 0.5, accuracy: 1e-6)
    }

    func testAccentColorDefaultsToOpaque() {
        XCTAssertEqual(HDRColorFactory.accentColor(for: nil).alphaComponent, 1.0, accuracy: 1e-6)
    }

    func testAccentColorIsBlueDominant() {
        let c = srgb(HDRColorFactory.accentColor(for: nil))
        XCTAssertGreaterThan(c.blueComponent, c.greenComponent)
        XCTAssertGreaterThan(c.greenComponent, c.redComponent)
    }

    // MARK: HDRColorFactory.activeTabTint

    func testActiveTabTintIsNilWithoutBase() {
        XCTAssertNil(HDRColorFactory.activeTabTint(base: nil, lightOnDark: true, screen: nil))
        XCTAssertNil(HDRColorFactory.activeTabTint(base: nil, lightOnDark: false, screen: nil))
    }

    func testLightOnDarkTintLiftsBlackToSubtleGrey() throws {
        let tint = try XCTUnwrap(HDRColorFactory.activeTabTint(base: .black, lightOnDark: true, screen: nil))
        let c = srgb(tint)
        XCTAssertEqual(c.redComponent, 0.12, accuracy: 0.01)
        XCTAssertEqual(c.greenComponent, 0.12, accuracy: 0.01)
        XCTAssertEqual(c.blueComponent, 0.13, accuracy: 0.01)
        XCTAssertEqual(c.alphaComponent, 0.10, accuracy: 1e-6)
    }

    func testLightOnDarkTintClampsToOneForWhite() throws {
        let tint = try XCTUnwrap(HDRColorFactory.activeTabTint(base: .white, lightOnDark: true, screen: nil))
        let c = srgb(tint)
        XCTAssertEqual(c.redComponent, 0.72, accuracy: 0.01)
        XCTAssertEqual(c.blueComponent, 0.73, accuracy: 0.01)
        XCTAssertEqual(c.alphaComponent, 0.10, accuracy: 1e-6)
    }

    func testLightOnDarkTintScalesMidGreyWithSixtyPercentGain() throws {
        let base = NSColor(srgbRed: 0.5, green: 0.5, blue: 0.5, alpha: 1)
        let tint = try XCTUnwrap(HDRColorFactory.activeTabTint(base: base, lightOnDark: true, screen: nil))
        XCTAssertEqual(srgb(tint).redComponent, 0.42, accuracy: 0.01)
    }

    func testNearWhiteLightPageReturnsNilForNativeGlass() {
        let base = NSColor(srgbRed: 0.95, green: 0.95, blue: 0.95, alpha: 1)
        XCTAssertNil(HDRColorFactory.activeTabTint(base: base, lightOnDark: false, screen: nil))
        XCTAssertNil(HDRColorFactory.activeTabTint(base: .white, lightOnDark: false, screen: nil))
    }

    func testLightPageTintUsesBaseAtSixPercentAlpha() throws {
        let base = NSColor(srgbRed: 0.2, green: 0.4, blue: 0.6, alpha: 1)
        let tint = try XCTUnwrap(HDRColorFactory.activeTabTint(base: base, lightOnDark: false, screen: nil))
        let c = srgb(tint)
        XCTAssertEqual(c.redComponent, 0.2, accuracy: 0.005)
        XCTAssertEqual(c.greenComponent, 0.4, accuracy: 0.005)
        XCTAssertEqual(c.blueComponent, 0.6, accuracy: 0.005)
        XCTAssertEqual(c.alphaComponent, 0.06, accuracy: 1e-6)
    }

    func testLightPageNotNearWhiteIfOneChannelIsBelowThreshold() throws {
        let base = NSColor(srgbRed: 1, green: 0.5, blue: 0.95, alpha: 1)
        XCTAssertNotNil(HDRColorFactory.activeTabTint(base: base, lightOnDark: false, screen: nil))
    }

    // MARK: ToolbarGlassView shape

    func testGlassCoversToolbar() {
        XCTAssertEqual(ToolbarGlassView.edgeHeight, 0)
        XCTAssertEqual(ToolbarGlassView.totalHeight, SafariMetrics.toolbarHeight)
        XCTAssertEqual(ToolbarGlassView.refractiveEdgeHeight, 26)
        XCTAssertEqual(ToolbarGlassView.refractiveTotalHeight, SafariMetrics.toolbarHeight + 26)
        XCTAssertEqual(ToolbarGlassView.refractiveContentClearance, 0)
    }

    func testDisableToolbarGlassHDRAppliesOnlyInGlassMode() {
        let prevGlass = BrowserSettings.shared.refractiveGlassToolbar
        let prevDisableHDR = BrowserSettings.shared.disableToolbarGlassHDR
        defer {
            BrowserSettings.shared.refractiveGlassToolbar = prevGlass
            BrowserSettings.shared.disableToolbarGlassHDR = prevDisableHDR
        }

        BrowserSettings.shared.refractiveGlassToolbar = false
        BrowserSettings.shared.disableToolbarGlassHDR = true
        XCTAssertFalse(BrowserSettings.shared.isToolbarGlassHDRDisabled, "Default mode must not activate glass-mode HDR disable")

        BrowserSettings.shared.refractiveGlassToolbar = true
        BrowserSettings.shared.disableToolbarGlassHDR = false
        XCTAssertFalse(BrowserSettings.shared.isToolbarGlassHDRDisabled)

        BrowserSettings.shared.disableToolbarGlassHDR = true
        XCTAssertTrue(BrowserSettings.shared.isToolbarGlassHDRDisabled)

        let glass = ToolbarGlassView(frame: NSRect(x: 0, y: 0, width: 600, height: 74))
        glass.apply(prefersLightInk: false, animated: false)
        let highlight = HDRPillHighlightView(frame: NSRect(x: 0, y: 0, width: 200, height: 31))
        highlight.updateHDRColors()
        XCTAssertTrue(highlight.isHidden, "HDRPillHighlightView must stay hidden when toolbar glass HDR is disabled")
        func hasFilter(_ layer: CALayer?, type: String) -> Bool {
            guard let layer else { return false }
            if let fs = layer.filters as? [NSObject], fs.contains(where: { ($0.value(forKey: "type") as? String) == type }) {
                return true
            }
            return (layer.sublayers ?? []).contains(where: { hasFilter($0, type: type) })
        }
        XCTAssertTrue(hasFilter(glass.layer, type: "sdrNormalize"), "Glass backdrop must attach sdrNormalize when toolbar glass HDR is disabled")
        if #available(macOS 26.0, *) {
            XCTAssertEqual(glass.layer?.preferredDynamicRange, .standard)
            BrowserSettings.shared.disableToolbarGlassHDR = false
            glass.apply(prefersLightInk: false, animated: false)
            XCTAssertFalse(hasFilter(glass.layer, type: "sdrNormalize"), "Re-enabling toolbar glass HDR must remove sdrNormalize")
            XCTAssertEqual(glass.layer?.preferredDynamicRange, .standard, "Default toolbar dynamic range must remain .standard rather than forcing .automatic")
        }
    }

    func testToolbarGlassHDRGuardSurvivesNSGlassEffectViewAppearanceAndTintRebuilds() {
        guard #available(macOS 26.0, *) else { return }
        let prevGlass = BrowserSettings.shared.refractiveGlassToolbar
        let prevDisableHDR = BrowserSettings.shared.disableToolbarGlassHDR
        defer {
            BrowserSettings.shared.refractiveGlassToolbar = prevGlass
            BrowserSettings.shared.disableToolbarGlassHDR = prevDisableHDR
            ToolbarGlassHDRGuard.shared.syncWithSettings()
        }

        BrowserSettings.shared.refractiveGlassToolbar = true
        BrowserSettings.shared.disableToolbarGlassHDR = true

        let win = NSWindow(
            contentRect: NSRect(x: -2000, y: -2000, width: 400, height: 80),
            styleMask: [.titled],
            backing: .buffered,
            defer: false
        )
        win.contentView?.wantsLayer = true
        let gv = NSGlassEffectView(frame: NSRect(x: 0, y: 0, width: 400, height: 80))
        gv.style = .regular
        gv.wantsLayer = true
        win.contentView?.addSubview(gv)
        ToolbarGlassHDRGuard.shared.register(gv)

        // An unregistered native glass view provides the OS-specific defaults.
        // AppKit's private filter parameters may vary with SDK and display conditions.
        let referenceWindow = NSWindow(
            contentRect: win.frame, styleMask: [.titled], backing: .buffered, defer: false
        )
        referenceWindow.contentView?.wantsLayer = true
        let reference = NSGlassEffectView(frame: gv.frame)
        reference.style = gv.style
        reference.wantsLayer = true
        referenceWindow.contentView?.addSubview(reference)

        // Trigger the exact deferred _NSCoreHostingView<RootView> filter rebuild that previously reset maxHeadroom=1.2 / clamp=1.308.
        gv.appearance = NSAppearance(named: .darkAqua)
        gv.tintColor = NSColor(srgbRed: 1, green: 1, blue: 1, alpha: 0.42)
        reference.appearance = gv.appearance
        reference.tintColor = gv.tintColor
        referenceWindow.displayIfNeeded()
        win.displayIfNeeded()
        RunLoop.main.run(until: Date().addingTimeInterval(0.05))

        func findFilters(_ layer: CALayer?, type: String) -> [(CALayer, NSObject)] {
            guard let layer else { return [] }
            var out: [(CALayer, NSObject)] = []
            if let fs = layer.filters as? [NSObject] {
                for f in fs where (f.value(forKey: "type") as? String) == type {
                    out.append((layer, f))
                }
            }
            for s in layer.sublayers ?? [] { out.append(contentsOf: findFilters(s, type: type)) }
            return out
        }

        let bgFilters = findFilters(gv.layer, type: "glassBackground")
        XCTAssertFalse(bgFilters.isEmpty, "NSGlassEffectView should materialize glassBackground filter after display")
        for (_, f) in bgFilters {
            XCTAssertEqual(f.value(forKey: "inputMaxHeadroom") as? Double, 1.0, "BeforeWaiting guard must keep glassBackground inputMaxHeadroom clamped to 1.0")
            XCTAssertEqual(f.value(forKey: "inputClamp") as? Double, 1.0, "BeforeWaiting guard must keep glassBackground inputClamp clamped to 1.0")
        }
        for (_, f) in findFilters(gv.layer, type: "vibrantColorMatrix") where f.value(forKey: "inputClamp") != nil {
            XCTAssertEqual(f.value(forKey: "inputClamp") as? Double, 1.0, "BeforeWaiting guard must keep vibrantColorMatrix inputClamp clamped to 1.0")
        }

        // Now live-toggle Disable HDR OFF and verify headroom AND native clamp cleanly restore without needing a relaunch.
        BrowserSettings.shared.disableToolbarGlassHDR = false
        win.displayIfNeeded()
        RunLoop.main.run(until: Date().addingTimeInterval(0.05))
        func verifyRestoredFilter(_ type: String, key: String) {
            let expected = findFilters(reference.layer, type: type).compactMap {
                $0.1.value(forKey: key) as? Double
            }.sorted()
            let actual = findFilters(gv.layer, type: type).compactMap {
                $0.1.value(forKey: key) as? Double
            }.sorted()
            XCTAssertFalse(expected.isEmpty, "Native reference must expose \(type).\(key)")
            XCTAssertEqual(actual.count, expected.count)
            for (restored, native) in zip(actual, expected) {
                XCTAssertEqual(restored, native, accuracy: 1e-5, "\(type).\(key) must restore to the native value")
            }
        }
        verifyRestoredFilter("glassBackground", key: "inputMaxHeadroom")
        verifyRestoredFilter("glassBackground", key: "inputClamp")
        verifyRestoredFilter("vibrantColorMatrix", key: "inputClamp")

        let overlay = ToolbarSDRClampOverlayView(frame: NSRect(x: 0, y: 0, width: 600, height: 52))
        XCTAssertTrue(overlay.isHidden)
        XCTAssertNil(overlay.hitTest(NSPoint(x: 100, y: 20)), "SDR clamp overlay must never intercept mouse events")
        overlay.isClampActive = true
        XCTAssertFalse(overlay.isHidden)
        XCTAssertFalse(findFilters(overlay.layer, type: "sdrNormalize").isEmpty, "SDR clamp overlay must carry an sdrNormalize backdrop filter")
        overlay.isClampActive = false
        XCTAssertTrue(overlay.isHidden)

        let outline = PassthroughSDROutlineView(cornerRadius: 19)
        XCTAssertTrue(outline.isHidden)
        XCTAssertNil(outline.hitTest(NSPoint(x: 10, y: 10)), "SDR outline must never intercept mouse events")
        outline.apply(enabled: true, isDark: false)
        XCTAssertFalse(outline.isHidden)
        XCTAssertEqual(outline.layer?.borderWidth ?? 0, 0.5, accuracy: 0.01)
        outline.apply(enabled: false, isDark: false)
        XCTAssertTrue(outline.isHidden)
        XCTAssertEqual(outline.layer?.borderWidth ?? -1, 0.0, accuracy: 0.01)
    }

    func testAdaptiveGlassSurfaceViewUsesNativeGlassTintColor() {
        guard #available(macOS 26.0, *) else { return }
        let surface = AdaptiveGlassSurfaceView(cornerRadius: 18, interactive: true)
        let lightTint = NSColor(srgbRed: 0.85, green: 0.88, blue: 0.94, alpha: 0.16)
        surface.apply(prefersLightInk: false, tintColor: lightTint, hdrDisabled: false, animated: false)

        let glassViews = surface.subviews.compactMap { $0 as? NSGlassEffectView }
        XCTAssertEqual(glassViews.count, 2)
        let lightGV = glassViews.first { $0.appearance?.name == .aqua }
        let darkGV = glassViews.first { $0.appearance?.name == .darkAqua }
        XCTAssertEqual(lightGV?.tintColor?.cgColor, lightTint.cgColor, "Light glass must receive native tintColor directly")
        XCTAssertNil(darkGV?.tintColor, "Inactive dark glass should not be mutated until needed")

        for sub in surface.subviews where !(sub is NSGlassEffectView) {
            XCTAssertTrue(sub.isHidden, "Flat tintOverlay must stay hidden on macOS 26+ so it never covers glass specular shine")
        }

        let darkTint = NSColor(srgbRed: 0.14, green: 0.18, blue: 0.28, alpha: 0.24)
        surface.apply(prefersLightInk: true, tintColor: darkTint, hdrDisabled: false, animated: false)
        XCTAssertEqual(darkGV?.tintColor?.cgColor, darkTint.cgColor, "Dark glass must receive native tintColor directly")

        if #available(macOS 27.0, *) {
            let win = NSWindow(
                contentRect: NSRect(x: -2000, y: -2000, width: 200, height: 80),
                styleMask: [.titled],
                backing: .buffered,
                defer: false
            )
            let target = NSStackView(frame: NSRect(x: 0, y: 0, width: 100, height: 36))
            surface.frame = target.frame
            surface.setInteractionTargetView(target)
            win.contentView?.addSubview(surface)
            win.contentView?.addSubview(target)
            win.displayIfNeeded()
            let flexCount = target.gestureRecognizers.filter { $0.name == "AppKit.FlexiGlass" }.count
            XCTAssertEqual(flexCount, 2, "Both light and dark NSGlassEffectViews must attach AppKit.FlexiGlass to the interaction target view")
        }
    }

    func testQuinticFalloffEndpoints() {
        XCTAssertEqual(ToolbarGlassView.quinticFalloff(0), 1, accuracy: 1e-12)
        XCTAssertEqual(ToolbarGlassView.quinticFalloff(1), 0, accuracy: 1e-12)
    }

    func testQuinticFalloffMidpointIsHalf() {
        XCTAssertEqual(ToolbarGlassView.quinticFalloff(0.5), 0.5, accuracy: 1e-12)
    }

    func testQuinticFalloffClampsOutOfRangeInputs() {
        XCTAssertEqual(ToolbarGlassView.quinticFalloff(-3), 1, accuracy: 1e-12)
        XCTAssertEqual(ToolbarGlassView.quinticFalloff(2.5), 0, accuracy: 1e-12)
    }

    func testQuinticFalloffIsPointSymmetricAroundHalf() {
        for u in stride(from: 0.0, through: 1.0, by: 0.05) {
            XCTAssertEqual(ToolbarGlassView.quinticFalloff(u) + ToolbarGlassView.quinticFalloff(1 - u),
                           1, accuracy: 1e-12)
        }
    }

    func testQuinticFalloffIsMonotonicDecreasing() {
        var previous = ToolbarGlassView.quinticFalloff(0)
        for u in stride(from: 0.01, through: 1.0, by: 0.01) {
            let v = ToolbarGlassView.quinticFalloff(u)
            XCTAssertLessThanOrEqual(v, previous + 1e-12)
            previous = v
        }
    }

    func testQuinticFalloffHasFlatShoulders() {
        // C2 smoothstep: the first derivative is ~0 near both endpoints.
        XCTAssertGreaterThan(ToolbarGlassView.quinticFalloff(0.001), 0.9999999)
        XCTAssertLessThan(ToolbarGlassView.quinticFalloff(0.999), 0.0000001 + 1e-9 + 1e-6)
    }

    // MARK: Glass profile and blur mask

    func testProfileIsSolidThroughToolbarAndFadesToZero() {
        // Default mode: solid across the full toolbar height with zero fade intruding into the webview.
        let defaultH = Double(ToolbarGlassView.totalHeight)
        for y in stride(from: 0.0, through: defaultH, by: 4) {
            XCTAssertEqual(ToolbarGlassView.profile(atY: y, viewHeight: defaultH), 1, "default mode y \(y) stays solid")
        }

        // Liquid Glass mode: solid through the toolbar, then monotonic quintic fade to 0 across refractiveEdgeHeight.
        let h = Double(ToolbarGlassView.refractiveTotalHeight)
        let toolbar = Double(SafariMetrics.toolbarHeight)
        let edge = Double(ToolbarGlassView.refractiveEdgeHeight)
        for y in stride(from: 0.0, through: toolbar, by: 4) {
            XCTAssertEqual(ToolbarGlassView.profile(atY: y, viewHeight: h, edgeHeight: edge), 1, "y \(y) is inside the toolbar")
        }
        XCTAssertEqual(ToolbarGlassView.profile(atY: h, viewHeight: h, edgeHeight: edge), 0, accuracy: 1e-12)
        var previous = 1.0
        for y in stride(from: toolbar, through: h, by: 0.5) {
            let v = ToolbarGlassView.profile(atY: y, viewHeight: h, edgeHeight: edge)
            XCTAssertLessThanOrEqual(v, previous + 1e-12)
            previous = v
        }
    }

    private func maskBytes(_ image: CGImage) -> [UInt8] {
        [UInt8](image.dataProvider!.data! as Data)
    }

    func testMaskImageMatchesProfile() throws {
        // Default mode: all rows full opacity (no bottom gradient fade).
        let defaultH = Double(ToolbarGlassView.totalHeight)
        let defaultImg = try XCTUnwrap(ToolbarGlassView.makeMaskImage(viewHeight: defaultH, rows: 32))
        let defaultBytes = maskBytes(defaultImg)
        for row in 0..<32 {
            XCTAssertEqual(defaultBytes[row * 4], 255, "default row \(row) has no fade")
        }

        // Liquid Glass mode: smooth quintic falloff matching `profile`.
        let h = Double(ToolbarGlassView.refractiveTotalHeight)
        let edge = Double(ToolbarGlassView.refractiveEdgeHeight)
        let image = try XCTUnwrap(ToolbarGlassView.makeMaskImage(viewHeight: h, edgeHeight: edge, rows: 64))
        XCTAssertEqual(image.width, 1)
        XCTAssertEqual(image.height, 64)
        let bytes = maskBytes(image)
        XCTAssertEqual(bytes[0], 255, "top row is full blur")
        XCTAssertEqual(bytes[63 * 4], 0, "bottom row has no blur")
        for row in 0..<64 {
            let i = row * 4
            XCTAssertEqual(bytes[i], bytes[i + 3], "grey equals alpha")
            let expected = UInt8((ToolbarGlassView.profile(atY: Double(row) / 63 * h, viewHeight: h, edgeHeight: edge) * 255).rounded())
            XCTAssertEqual(bytes[i], expected, "row \(row)")
        }
    }

    func testGlassViewBuildsAndAppliesColours() {
        let view = ToolbarGlassView(frame: NSRect(x: 0, y: 0, width: 400, height: ToolbarGlassView.totalHeight))
        view.layoutSubtreeIfNeeded()
        view.apply(prefersLightInk: true, sampledColor: .systemRed, animated: false)
        view.apply(prefersLightInk: false, customVeilColor: .white, animated: false)
        XCTAssertNil(view.hitTest(NSPoint(x: 10, y: 10)), "the glass never takes clicks")
    }

    func testDefaultModeHasNoGradientOverhangWhileLiquidGlassKeepsFade() {
        let prev = BrowserSettings.shared.refractiveGlassToolbar
        defer { BrowserSettings.shared.refractiveGlassToolbar = prev }

        BrowserSettings.shared.refractiveGlassToolbar = false
        XCTAssertEqual(ToolbarGlassView.activeTotalHeight, SafariMetrics.toolbarHeight,
                       "Default toolbar must end strictly at toolbarHeight with zero webview intrusion")

        BrowserSettings.shared.refractiveGlassToolbar = true
        XCTAssertEqual(ToolbarGlassView.activeTotalHeight, SafariMetrics.toolbarHeight + ToolbarGlassView.refractiveEdgeHeight,
                       "Liquid Glass toolbar must keep its 26pt smooth fade overhang")
    }

    func testTranslucentAndOpaqueFixedHeaderSeamsZeroBleedInLiquidGlass() {
        let prev = BrowserSettings.shared.refractiveGlassToolbar
        defer { BrowserSettings.shared.refractiveGlassToolbar = prev }
        BrowserSettings.shared.refractiveGlassToolbar = true

        let h = ToolbarGlassView.refractiveTotalHeight
        let seamY = Double(SafariMetrics.toolbarHeight + ToolbarGlassView.refractiveContentClearance)
        let view = ToolbarGlassView(frame: NSRect(x: 0, y: 0, width: 1200, height: h))
        view.layoutSubtreeIfNeeded()

        // 1. Translucent frosted fixed header (e.g. YouTube rgba(255,255,255,0.90))
        let frosted = NSColor(srgbRed: 1, green: 1, blue: 1, alpha: 0.90)
        view.apply(prefersLightInk: false, sampledColor: frosted, fixedHeaderColor: frosted, animated: false)
        let translucentTint = view.tintGradientStopsForTesting
        let peakTranslucent = translucentTint.map(\.alpha).max() ?? 0
        XCTAssertEqual(Double(peakTranslucent), 0.90, accuracy: 0.01,
                       "Translucent fixed bar tint must peak at bar alpha (0.90), not opaque 1.0")
        let afterSeamTranslucent = translucentTint.first(where: { $0.location * Double(h) >= seamY + 0.015 })
        XCTAssertEqual(Double(afterSeamTranslucent?.alpha ?? 1.0), 0.0, accuracy: 0.001,
                       "Translucent fixed bar tint must drop to 0 strictly at webPageTopInset with zero overlap")

        let maskStops = view.backdropMaskStopsForTesting
        let beforeSeamMask = maskStops.last(where: { $0.location * Double(h) <= seamY - 0.015 })
        XCTAssertEqual(Double(beforeSeamMask?.alpha ?? 0.0), 1.0, accuracy: 0.001,
                       "Backdrop frost mask must stay 1.0 right up to webPageTopInset so text stays blurred above fixed headers")
        let afterSeamMask = maskStops.first(where: { $0.location * Double(h) >= seamY + 0.015 })
        XCTAssertEqual(Double(afterSeamMask?.alpha ?? 1.0), 0.0, accuracy: 0.001,
                       "Backdrop mask must drop strictly to 0 immediately at webPageTopInset with zero bleed")

        // 2. Opaque fixed header (e.g. Apple dark bar)
        let opaque = NSColor(srgbRed: 22.0 / 255.0, green: 22.0 / 255.0, blue: 23.0 / 255.0, alpha: 1.0)
        view.apply(prefersLightInk: true, sampledColor: opaque, fixedHeaderColor: opaque, animated: false)
        let opaqueTint = view.tintGradientStopsForTesting
        let peakOpaque = opaqueTint.map(\.alpha).max() ?? 0
        XCTAssertEqual(Double(peakOpaque), 1.0, accuracy: 0.001,
                       "Opaque fixed bar tint must reach 1.0 at the seam")
    }
}
