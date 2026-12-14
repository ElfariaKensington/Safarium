import AppKit
import QuartzCore

/// The toolbar's glass. The web view runs behind the toolbar (the page carries a matching top inset, see
/// `installUnderToolbarInset` in BrowserCore), so this view only has to frost whatever is behind it:
///
/// - y = 0 ..< `SafariMetrics.toolbarHeight`: full blur plus a tint of the page's top colour.
/// - a short `edgeHeight` below the toolbar where blur and tint fade out, so the toolbar has a soft bottom edge
///   instead of a line.
///
/// It has no scroll-dependent states: at the top of a page the glass sits over the page's own background
/// (the inset), and scrolled content simply slides under it.
final class ToolbarGlassView: NSView {
    enum EdgeOrientation {
        case top
        case left
    }

    /// Standard (Default) mode has no bottom gradient transition so the toolbar never eats into the webview area.
    static let edgeHeight: CGFloat = 0.0
    static var totalHeight: CGFloat { SafariMetrics.toolbarHeight + edgeHeight }
    /// Soft fade for Refractive Liquid Glass mode so glass disappears seamlessly without intruding into the page.
    static let refractiveEdgeHeight: CGFloat = 26.0
    /// Extra top page clearance in Liquid Glass mode (0pt so sticky/fixed headers dock flush under the toolbar with no peeking gap).
    static let refractiveContentClearance: CGFloat = 0.0
    static var refractiveTotalHeight: CGFloat { SafariMetrics.toolbarHeight + refractiveEdgeHeight }
    /// Soft Edge mode: stays strictly inside the toolbar stack (`0 pt` overhang so it never eats into the webview)
    /// Blur and tint share the same fade on a free edge.
    static let softEdgeExtraHeight: CGFloat = 0.0
    static var activeSoftEdgeExtraHeight: CGFloat {
        BrowserSettings.shared.isSoftEdgeToolbarActive ? softEdgeExtraHeight : 0.0
    }
    static var activeTotalHeight: CGFloat {
        BrowserSettings.shared.refractiveGlassToolbar ? refractiveTotalHeight : totalHeight + activeSoftEdgeExtraHeight
    }

    static let blurRadius: Double = 18.0
    static let softEdgeBlurRadius: Double = 15.0
    static let softEdgeOpacity: CGFloat = 0.90
    static let neutralBlackOpacity: CGFloat = 0.20
    static let refractiveDisplacementAmount: Double = 6.5
    static let refractiveChromaticAmount: Double = 3.98
    static let refractiveSaturationAmount: Double = 1.98
    static let refractiveRippleStrength: Double = 0.69
    static let refractiveRippleFrequency: Double = 4.8
    static let refractiveVerticalCurve: Double = 1.50

    let orientation: EdgeOrientation
    private var backdropLayer: CALayer?
    private let tintOverlayView = PassthroughReflectionView()
    private let reflectionOverlayView = PassthroughReflectionView()
    private let fixedReflectionContainerLayer = CALayer()
    private var fixedReflectionBackdropLayer: CALayer?
    private let fixedReflectionMaskLayer = CAGradientLayer()
    private let tintLayer = CAGradientLayer()
    // Chromium leaves canvas above the first painted row. Back only that
    // empty space with the row color. Fading this backing would expose the
    // canvas a second time as the foreground tint falls off.
    private let pageTopFill = CALayer()
    // The backdrop layer already follows each compositor frame. During a
    // gesture let it show through the last sampled tint, including over media
    // where the renderer cannot supply a reliable solid CSS background.
    private var scrolling = false
    private var usesPageTint = false
    private(set) var neutralFrost = false
    private(set) var softEdgeTopColor: NSColor?
    private(set) var lastTintDuration: TimeInterval = 0
    var pageTintOpacity: Float { tintLayer.opacity }
    func setScrolling(_ active: Bool) {
        guard scrolling != active else { return }
        scrolling = active
        guard usesPageTint else { return }
        CATransaction.begin()
        CATransaction.setAnimationDuration(active ? 0.06 : 0.18)
        tintLayer.opacity = active ? 0.28 : 1
        CATransaction.commit()
    }

    private var lastPageOffset: CGFloat?
    var pageTopFillHeight: CGFloat { pageTopFill.isHidden ? 0 : pageTopFill.bounds.height }
    var pageTopFillColor: CGColor? { pageTopFill.backgroundColor }

    func updatePageOffset(_ pageOffset: CGFloat?) {
        // The document scrolls behind a docked surface. Its offset cannot
        // expose the underlying page through the toolbar while it is docked.
        let offset = hasFixedHeader ? 0 : pageOffset
        if offset == nil && lastPageOffset == nil && pageTopFill.bounds.height == 0 { return }
        let previous = lastPageOffset
        lastPageOffset = offset
        if let offset, let previous, offset >= topBarHeight, previous >= topBarHeight { return }
        guard !pageTopFill.isHidden else { return }
        let height = offset.map { max(0, min(bounds.height, topBarHeight) - max(0, $0)) } ?? 0
        let frame = CGRect(x: 0, y: bounds.height - height, width: bounds.width, height: height)
        guard pageTopFill.frame != frame else { return }
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        pageTopFill.frame = frame
        CATransaction.commit()
    }

    private var liquidGlassView: NSView?
    private var liquidGlassLightView: NSView?
    private var liquidGlassDarkView: NSView?
    private var glassCrossfadeGen: Int = 0
    private let liquidGlassMaskLayer = CAGradientLayer()
    private let backdropFadeMaskLayer = CAGradientLayer()
    private let lShapeLiquidMaskLayer = CALayer()
    private let lShapeBackdropMaskLayer = CALayer()
    private let lShapeTintMaskLayer = CALayer()
    private let railFill = CALayer()

    // The main pane is resized only at the end of the sidebar slide.
    // Move the fill with the icon column during the intervening frames.
    func setRailSlideOffset(_ offset: CGFloat) {
        guard railFill.superlayer != nil else { return }
        railFill.position.x = offset + railFill.bounds.width * 0.5
    }

    private let dockedBlurMask = CALayer()
    private let dockedTintMask = CALayer()
    private var fallbackEffectView: NSVisualEffectView?
    private var builtForExtent: CGFloat = -1
    private var builtForSize: CGSize = .zero
    private var isRefractiveGlassEnabled: Bool = false
    private(set) var isSoftEdgeEnabled: Bool = false
    private var appliedRefractiveFrost: Double = -1.0
    private var appliedDisableToolbarGlassHDR: Bool = false
    private var hasFixedHeader: Bool = false
    var isShowingFixedHeader: Bool { hasFixedHeader }

    /// Test-only snapshots of tint gradient stops and backdrop fade mask stops.
    var tintGradientStopsForTesting: [(location: Double, alpha: CGFloat)] {
        guard let locs = tintLayer.locations, let cols = tintLayer.colors as? [CGColor], locs.count == cols.count else { return [] }
        return zip(locs, cols).map { ($0.doubleValue, $1.alpha) }
    }

    var tintGradientColorStopsForTesting: [(location: Double, red: CGFloat, green: CGFloat, blue: CGFloat, alpha: CGFloat)] {
        guard let locs = tintLayer.locations, let cols = tintLayer.colors as? [CGColor], locs.count == cols.count,
              let srgb = CGColorSpace(name: CGColorSpace.sRGB) else { return [] }
        return zip(locs, cols).compactMap { loc, col in
            guard let c = col.converted(to: srgb, intent: .defaultIntent, options: nil),
                  let comps = c.components, comps.count >= 3 else { return nil }
            return (loc.doubleValue, comps[0], comps[1], comps[2], c.alpha)
        }
    }

    var backdropMaskStopsForTesting: [(location: Double, alpha: CGFloat)] {
        guard let locs = backdropFadeMaskLayer.locations, let cols = backdropFadeMaskLayer.colors as? [CGColor], locs.count == cols.count else { return [] }
        return zip(locs, cols).map { ($0.doubleValue, $1.alpha) }
    }
    private var lastPrefersLightInk: Bool = false
    private var lastSampledColor: NSColor?
    private var lastCustomVeilColor: NSColor?
    private var lastIsStartPage = false
    private var lastFixedHeaderColor: NSColor?

    /// Non-zero when Vertical tab layout is active: extends the single unified glass surface down
    /// the left edge (`0 ..< verticalRailWidth`) as one seamless L-shape with the top toolbar.
    var verticalRailWidth: CGFloat = 0 {
        didSet {
            guard abs(verticalRailWidth - oldValue) > 0.5 else { return }
            builtForSize = .zero
            needsLayout = true
            updateBlurMask()
        }
    }

    /// Top toolbar stack height (`52pt` compact/vertical, `86pt` separate) used as the bottom edge
    /// of the top glass band when `verticalRailWidth > 0`.
    var topBarHeight: CGFloat = SafariMetrics.toolbarHeight {
        didSet {
            guard abs(topBarHeight - oldValue) > 0.5 else { return }
            builtForSize = .zero
            needsLayout = true
            updateBlurMask()
        }
    }

    init(orientation: EdgeOrientation = .top, frame frameRect: NSRect = .zero) {
        self.orientation = orientation
        super.init(frame: frameRect)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.masksToBounds = true
        buildLayers()
        apply(prefersLightInk: false, animated: false)
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not supported") }

    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    /// Overhang applied to `liquidGlassView` along its open sides so `NSGlassEffectView`'s
    /// curved borders lie outside `ToolbarGlassView.bounds` while preserving its optical edge refraction.
    private static let liquidGlassOverhang: CGFloat = 56.0

    override func layout() {
        super.layout()
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        backdropLayer?.frame = bounds
        tintOverlayView.frame = bounds
        reflectionOverlayView.frame = bounds
        fixedReflectionContainerLayer.frame = bounds
        fixedReflectionBackdropLayer?.frame = bounds
        fixedReflectionMaskLayer.frame = bounds
        tintLayer.frame = tintOverlayView.bounds
        let o = Self.liquidGlassOverhang
        let expandedGlassFrame: NSRect
        if verticalRailWidth > 0.5 {
            expandedGlassFrame = NSRect(x: -o, y: -o, width: bounds.width + o * 2, height: bounds.height + o)
        } else if orientation == .left {
            expandedGlassFrame = NSRect(x: 0, y: -o, width: bounds.width, height: bounds.height + o * 2)
        } else {
            expandedGlassFrame = NSRect(x: -o, y: 0, width: bounds.width + o * 2, height: bounds.height)
        }
        liquidGlassView?.frame = expandedGlassFrame
        let innerGlassBounds = NSRect(origin: .zero, size: expandedGlassFrame.size)
        liquidGlassLightView?.frame = innerGlassBounds
        liquidGlassDarkView?.frame = innerGlassBounds
        liquidGlassMaskLayer.frame = innerGlassBounds
        lShapeLiquidMaskLayer.frame = innerGlassBounds
        backdropFadeMaskLayer.frame = bounds
        lShapeBackdropMaskLayer.frame = bounds
        let extent = (orientation == .left) ? bounds.width : bounds.height
        let sizeChanged = abs(extent - builtForExtent) > 0.5 || abs(bounds.width - builtForSize.width) > 0.5 || abs(bounds.height - builtForSize.height) > 0.5
        if sizeChanged {
            updateBlurMask()
        }
        CATransaction.commit()
        if sizeChanged && bounds.height > 1 {
            // Recompute tintLayer gradient stops for the exact laid-out height (critical when switching
            // between 92pt top-only mode and full-height L-shape vertical mode, or resizing the window).
            apply(
                prefersLightInk: lastPrefersLightInk,
                sampledColor: lastSampledColor,
                customVeilColor: lastCustomVeilColor,
                isStartPage: lastIsStartPage,
                fixedHeaderColor: lastFixedHeaderColor,
                pageOffset: lastPageOffset,
                neutralTop: neutralFrost,
                animated: false
            )
        } else if isRefractiveGlassEnabled && BrowserSettings.shared.disableToolbarGlassHDR {
            // Re-clamp newly materialized NSGlassEffectView internal filter sublayers after layout.
            HDRColorFactory.applyToolbarGlassHDRPolicy(disabled: true, recursivelyTo: layer)
        }
    }

    // MARK: - Shape

    /// C² smoothstep falloff: 1 at `u <= 0`, 0 at `u >= 1`, zero slope and curvature at both ends (no banding).
    static func quinticFalloff(_ u: Double) -> Double {
        let c = min(1.0, max(0.0, u))
        return 1.0 - c * c * c * (c * (c * 6.0 - 15.0) + 10.0)
    }

    /// Opacity profile from the top of the view (y = 0) to its bottom: solid through the toolbar, then a soft fade
    /// when `edgeHeight > 0` (Liquid Glass mode). Default mode (`edgeHeight == 0`) stays solid across the toolbar.
    /// Compact mode holds through 22 pt, then fades to the page or header by 52 pt.
    static let softEdgeFadeHeight: Double = 30.0
    static let headerBlendHeight = softEdgeFadeHeight
    static func softEdgeProfile(atY y: Double, bandHeight h: Double) -> Double {
        let fade = min(softEdgeFadeHeight, max(1.0, h))
        let solidEnd = max(0.0, h - fade)
        guard y > solidEnd else { return 1.0 }
        return quinticFalloff(min(1.0, (y - solidEnd) / fade))
    }

    /// Interpolates two sRGB colors cleanly across a gradient stop.
    static func interpolateSRGBColor(from start: NSColor, to end: NSColor, fraction t: CGFloat) -> NSColor {
        let f = min(1.0, max(0.0, t))
        let a = start.usingColorSpace(.sRGB) ?? start
        let b = end.usingColorSpace(.sRGB) ?? end
        // Interpolate premultiplied components. Straight RGB introduces
        // a dark band as a translucent black stop approaches an opaque bar.
        let alpha = a.alphaComponent * (1 - f) + b.alphaComponent * f
        guard alpha > 0 else { return .clear }
        let weight = b.alphaComponent * f / alpha
        return NSColor(
            srgbRed: a.redComponent + (b.redComponent - a.redComponent) * weight,
            green: a.greenComponent + (b.greenComponent - a.greenComponent) * weight,
            blue: a.blueComponent + (b.blueComponent - a.blueComponent) * weight,
            alpha: alpha
        )
    }

    static func profile(atY y: Double, viewHeight h: Double, edgeHeight edge: Double = Double(edgeHeight)) -> Double {
        guard edge > 0.5 else { return 1.0 }
        let solidEnd = max(0, h - edge)
        if y <= solidEnd { return 1.0 }
        return quinticFalloff((y - solidEnd) / max(1, h - solidEnd))
    }

    // MARK: - Colour

    /// `customVeilColor`: native pages (Start Page, History, error page) pass their own colour.
    /// `fixedHeaderColor` / `sampledColor`: the page's top colour.
    func apply(
        prefersLightInk: Bool,
        sampledColor: NSColor? = nil,
        customVeilColor: NSColor? = nil,
        isStartPage: Bool = false,
        fixedHeaderColor: NSColor? = nil,
        pageOffset: CGFloat? = nil,
        neutralTop: Bool = false,
        animated: Bool
    ) {
        let inkChanged = lastPrefersLightInk != prefersLightInk
        lastPrefersLightInk = prefersLightInk
        lastSampledColor = sampledColor
        lastCustomVeilColor = customVeilColor
        lastIsStartPage = isStartPage
        lastFixedHeaderColor = fixedHeaderColor

        let refractive = BrowserSettings.shared.refractiveGlassToolbar
        let frost = BrowserSettings.shared.refractiveGlassFrost
        let disableHDR = refractive && BrowserSettings.shared.disableToolbarGlassHDR
        let soft = BrowserSettings.shared.isSoftEdgeToolbarActive && orientation == .top
        let enteringNeutral = soft && neutralTop && !neutralFrost
        let frostChanged = neutralFrost != (soft && neutralTop)
        neutralFrost = soft && neutralTop
        if soft != isSoftEdgeEnabled || refractive != isRefractiveGlassEnabled
            || (refractive && abs(frost - appliedRefractiveFrost) > 0.05)
            || disableHDR != appliedDisableToolbarGlassHDR {
            isRefractiveGlassEnabled = refractive
            appliedRefractiveFrost = frost
            appliedDisableToolbarGlassHDR = disableHDR
            isSoftEdgeEnabled = soft
            updateBackdropFiltersForMode()
        } else if frostChanged, soft, let backdrop = backdropLayer {
            // Keep the blur, capture scale and mask attached across 1x.
            // Only saturation changes during a pinch.
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            backdrop.setValue(neutralFrost ? 0.0 : 1.0, forKeyPath: "filters.colorSaturate.inputAmount")
            CATransaction.commit()
        }

        fallbackEffectView?.appearance = NSAppearance(named: prefersLightInk ? .darkAqua : .aqua)

        let neutral = prefersLightInk
            ? NSColor(srgbRed: 0.11, green: 0.11, blue: 0.12, alpha: 1)
            : NSColor(srgbRed: 1, green: 1, blue: 1, alpha: 1)
        // The sampled hue belongs to the page and the lower seam only.
        // Use the same hysteresis decision as the controls and sidebar.
        let white: CGFloat = prefersLightInk ? 0 : 1
        let softTint = NSColor(srgbRed: white, green: white, blue: white, alpha: 1)
        let base: NSColor
        let strength: CGFloat
        if neutralFrost {
            // Keep the frost strength stable while panning over saturated images.
            base = softTint
            strength = prefersLightInk ? Self.neutralBlackOpacity : 1
        } else if let customVeilColor {
            base = soft && !isStartPage ? softTint : customVeilColor
            strength = refractive ? 0.08 : 0.24 // native pages: their wallpaper/background shows through clearly
        } else if let bar = fixedHeaderColor?.usingColorSpace(.sRGB) {
            // A fixed bar sits right under the toolbar, and the page paints a matching fixed veil
            // behind `0..toolbarHeight`. Keep real glass (blur + soft edge) with a subtle matching tint
            // so the toolbar and fixed bar blend into one continuous surface with zero brightness step.
            base = bar.withAlphaComponent(1)
            strength = refractive ? 0.12 : 0.32
        } else if soft {
            base = softTint
            strength = prefersLightInk ? Self.neutralBlackOpacity : Self.softEdgeOpacity
        } else if let page = sampledColor?.usingColorSpace(.sRGB) {
            base = neutral.blended(withFraction: prefersLightInk ? 0.85 : 0.7, of: page) ?? page
            strength = refractive ? (prefersLightInk ? 0.10 : 0.06) : (prefersLightInk ? 0.72 : 0.66)
        } else {
            base = neutral
            strength = refractive ? (prefersLightInk ? 0.10 : 0.06) : (prefersLightInk ? 0.72 : 0.66)
        }

        let h = Double(max(bounds.height, refractive ? Self.refractiveTotalHeight : Self.totalHeight))
        let hasFixed = (fixedHeaderColor != nil) && (orientation == .top)
        let fixedHeaderChanged = (hasFixed != hasFixedHeader)
        hasFixedHeader = hasFixed
        if fixedHeaderChanged {
            // Update only the mask geometry — never rebuild CAFilters or CPU refraction maps on fixed-bar transitions.
            updateBlurMask()
        }

        // Toolbar seam position inside `ToolbarGlassView`:
        // - Default mode: exact toolbar stack height (`48pt` compact, `82pt` separate).
        // - Liquid Glass + fixed bar: exact `webPageTopInset` (`toolbarStack + refractiveContentClearance`,
        //   i.e. `58pt` compact, `92pt` separate) so the clear-glass -> opaque-bar gradient joins the fixed bar
        //   with zero gap and zero spillover onto the bar.
        let activeEdge = refractive ? Double(Self.refractiveEdgeHeight) : Double(Self.edgeHeight)
        let nonFixedTail = refractive ? Double(Self.refractiveEdgeHeight) : (isSoftEdgeEnabled ? Double(Self.softEdgeExtraHeight) : Double(Self.edgeHeight))
        let baseBarHeight = (verticalRailWidth > 0.5)
            ? Double(topBarHeight)
            : max(1.0, h - nonFixedTail)
        let toolbarEnd: Double = (refractive && hasFixed)
            ? min(h, baseBarHeight + Double(Self.refractiveContentClearance))
            : baseBarHeight

        var colors: [CGColor] = []
        var locations: [NSNumber] = []
        if hasFixed, let bar = fixedHeaderColor?.usingColorSpace(.sRGB) {
            if refractive {
                // Liquid Glass: keep the top clear refractive glass so scrolled page content shines through,
                // then smoothly gradient ABOVE NSGlassEffectView into the fixed bar's exact color & opacity
                // right at `toolbarEnd`. For translucent frosted bars (e.g. YouTube rgba(255,255,255,0.9)),
                // peak at the bar's actual alpha and stop right at `toolbarEnd` so above/below match 1:1 with
                // zero brightness step or double-tinting.
                let isTranslucentBar = bar.alphaComponent < 0.98
                let targetA: CGFloat = isTranslucentBar ? max(0.72, min(0.96, bar.alphaComponent)) : 1.0
                let seamLoc = min(1.0, (isTranslucentBar ? max(0.0, toolbarEnd - 0.02) : toolbarEnd) / h)
                let endLoc = isTranslucentBar ? seamLoc : min(1.0, (toolbarEnd + 0.5) / h)
                let afterLoc = min(1.0, (isTranslucentBar ? (toolbarEnd + 0.02) : (toolbarEnd + 1.0)) / h)
                // Smooth full-height S-curve ramp starting gently inside the toolbar and reaching 100% of
                // `targetA` by ~95% of `toolbarEnd`, leaving a seamless full-match cushion right above the
                // fixed header (eliminating abrupt 14pt dark/light bands below the tab pills).
                let stops: [(Double, CGFloat)] = [
                    (0.0, 0.0),
                    (seamLoc * 0.16, targetA * 0.04),
                    (seamLoc * 0.34, targetA * 0.18),
                    (seamLoc * 0.52, targetA * 0.44),
                    (seamLoc * 0.68, targetA * 0.72),
                    (seamLoc * 0.80, targetA * 0.89),
                    (seamLoc * 0.90, targetA * 0.97),
                    (seamLoc * 0.95, targetA),
                    (seamLoc, targetA),
                    (endLoc, targetA),
                    (afterLoc, 0.0),
                    (1.0, 0.0)
                ]
                for (loc, a) in stops {
                    locations.append(NSNumber(value: loc))
                    colors.append(bar.withAlphaComponent(a).cgColor)
                }
            } else if isSoftEdgeEnabled {
                // Soft Edge mode on a fixed header: hold the toolbar's top shade across `0 ..< fadeStart`
                // (`22 pt` in 52 pt compact mode), then smoothly transition over `headerBlendHeight` (`30 pt`)
                // into the exact fixed header edge color at `toolbarEnd` (`0 pt` overhang into the webview).
                let topStrength = prefersLightInk ? Self.neutralBlackOpacity : Self.softEdgeOpacity
                let topBar = softTint.withAlphaComponent(topStrength * bar.alphaComponent)
                let bottomBar = bar
                let spanEnd = min(h, toolbarEnd)
                let fadeStart = max(0.0, spanEnd - Self.headerBlendHeight)
                let endLoc = min(1.0, spanEnd / h)
                let hasClearTail = endLoc < 0.999
                let steps = hasClearTail ? 8 : 10
                locations.append(0.0)
                colors.append(topBar.cgColor)
                for i in 0...steps {
                    let frac = Double(i) / Double(steps)
                    let y = fadeStart + frac * max(0.0, spanEnd - fadeStart)
                    let t = CGFloat(1.0 - Self.quinticFalloff(frac))
                    locations.append(NSNumber(value: min(1.0, y / h)))
                    colors.append(Self.interpolateSRGBColor(from: topBar, to: bottomBar, fraction: t).cgColor)
                }
                if hasClearTail {
                    let afterLoc = min(1.0, (spanEnd + 0.5) / h)
                    locations.append(NSNumber(value: afterLoc))
                    colors.append(bottomBar.withAlphaComponent(0.0).cgColor)
                    locations.append(1.0)
                    colors.append(bottomBar.withAlphaComponent(0.0).cgColor)
                }
            } else {
                // Default mode: uniform toolbar tint matching the fixed bar, stopping strictly at `toolbarEnd`
                // with zero gradient transition or spillover into the webview area.
                let targetAlpha = max(0.35, min(1.0, bar.alphaComponent))
                let endLoc = min(1.0, toolbarEnd / h)
                if endLoc >= 0.999 {
                    locations = [0.0, 1.0]
                    colors = [bar.withAlphaComponent(targetAlpha).cgColor, bar.withAlphaComponent(targetAlpha).cgColor]
                } else {
                    let afterLoc = min(1.0, (toolbarEnd + 0.5) / h)
                    locations = [0.0, NSNumber(value: endLoc), NSNumber(value: afterLoc), 1.0]
                    colors = [
                        bar.withAlphaComponent(targetAlpha).cgColor,
                        bar.withAlphaComponent(targetAlpha).cgColor,
                        bar.withAlphaComponent(0.0).cgColor,
                        bar.withAlphaComponent(0.0).cgColor
                    ]
                }
            }
        } else if verticalRailWidth > 0.5 {
            // In full-height L-shape vertical mode, run the top-toolbar surface over `0 ..< topBarHeight`
            // (plus `activeEdge` fade in Liquid Glass mode, or in-band `softEdgeFadeHeight` in Soft Edge mode).
            let topTotal = Double(topBarHeight)
            let topSolid = (isSoftEdgeEnabled && !isRefractiveGlassEnabled)
                ? max(0.0, topTotal - Self.softEdgeFadeHeight)
                : topTotal
            locations.append(0.0)
            colors.append(base.withAlphaComponent(strength).cgColor)
            locations.append(NSNumber(value: min(1.0, topSolid / h)))
            colors.append(base.withAlphaComponent(strength).cgColor)
            if activeEdge > 0.5 {
                let fadeEnd = min(h, topTotal + activeEdge)
                let fadeStops = 10
                for i in 1...fadeStops {
                    let frac = Double(i) / Double(fadeStops)
                    let yPos = topSolid + frac * (fadeEnd - topSolid)
                    let a = strength * CGFloat(Self.quinticFalloff(frac))
                    locations.append(NSNumber(value: min(1.0, yPos / h)))
                    colors.append(base.withAlphaComponent(a).cgColor)
                }
            } else if isSoftEdgeEnabled && !isRefractiveGlassEnabled {
                let fadeStops = 10
                for i in 1...fadeStops {
                    let frac = Double(i) / Double(fadeStops)
                    let yPos = topSolid + frac * (topTotal - topSolid)
                    let a = strength * CGFloat(Self.quinticFalloff(frac))
                    locations.append(NSNumber(value: min(1.0, yPos / h)))
                    colors.append(base.withAlphaComponent(a).cgColor)
                }
            } else {
                locations.append(NSNumber(value: min(1.0, (topSolid + 0.5) / h)))
                colors.append(base.withAlphaComponent(0.0).cgColor)
            }
            locations.append(1.0)
            colors.append(base.withAlphaComponent(0.0).cgColor)
        } else if activeEdge <= 0.5 && isSoftEdgeEnabled && orientation == .top {
            // Soft Edge: the tint follows the blur's in-band falloff (12 stops, as the normaliser expects).
            // 12 stops: solid at the top and at the start of the fade, then 10 stops across the fade.
            let fadeStart = max(0.0, h - Self.softEdgeFadeHeight)
            locations.append(0.0)
            colors.append(base.withAlphaComponent(strength).cgColor)
            for i in 0..<11 {
                let y = fadeStart + Double(i) / 10.0 * (h - fadeStart)
                locations.append(NSNumber(value: min(1.0, y / h)))
                colors.append(base.withAlphaComponent(strength * CGFloat(Self.softEdgeProfile(atY: y, bandHeight: h))).cgColor)
            }
        } else if activeEdge <= 0.5 {
            // Default mode: solid uniform tint across the toolbar with zero bottom fade gradient.
            locations = [0.0, 1.0]
            colors = [base.withAlphaComponent(strength).cgColor, base.withAlphaComponent(strength).cgColor]
        } else {
            let stops = 12
            for i in 0..<stops {
                let loc = Double(i) / Double(stops - 1)
                locations.append(NSNumber(value: loc))
                colors.append(base.withAlphaComponent(strength * CGFloat(Self.profile(atY: loc * h, viewHeight: h, edgeHeight: activeEdge))).cgColor)
            }
        }

        // Pad/resample any gradient to exactly 12 stops so Core Animation can ALWAYS interpolate
        // `tintLayer.colors` and `tintLayer.locations` smoothly across fixed/non-fixed/default/refractive changes.
        func normalizeTo12Stops(_ inLocs: [NSNumber], _ inCols: [CGColor]) -> ([NSNumber], [CGColor]) {
            let targetCount = 12
            guard !inCols.isEmpty, inCols.count == inLocs.count else { return (inLocs, inCols) }
            if inCols.count == targetCount { return (inLocs, inCols) }
            var outL = inLocs
            var outC = inCols
            while outC.count < targetCount {
                outL.append(outL.last!)
                outC.append(outC.last!)
            }
            if outC.count > targetCount {
                outL = Array(outL.prefix(targetCount))
                outC = Array(outC.prefix(targetCount))
            }
            return (outL, outC)
        }
        let (normLocations, normColors) = normalizeTo12Stops(locations, colors)

        if #available(macOS 26.0, *),
           let host = liquidGlassView,
           let lightGV = liquidGlassLightView as? NSGlassEffectView,
           let darkGV = liquidGlassDarkView as? NSGlassEffectView {
            host.isHidden = !refractive
            host.alphaValue = refractive ? 1.0 : 0.0
            for gv in [lightGV, darkGV] {
                if gv.style != .clear { gv.style = .clear }
                if abs(gv.cornerRadius - Self.refractiveEdgeHeight) > 0.01 {
                    gv.cornerRadius = Self.refractiveEdgeHeight
                }
                if gv.tintColor != nil { gv.tintColor = nil }
                if gv.isHidden { gv.isHidden = false }
            }
            let targetLightOpacity: Float = prefersLightInk ? 0.0 : 1.0
            let targetDarkOpacity: Float = prefersLightInk ? 1.0 : 0.0
            let curLight = lightGV.layer?.opacity ?? Float(lightGV.alphaValue)
            let curDark = darkGV.layer?.opacity ?? Float(darkGV.alphaValue)
            let needsSwap = abs(curLight - targetLightOpacity) > 0.01 || abs(curDark - targetDarkOpacity) > 0.01
            if needsSwap {
                CATransaction.begin()
                if refractive && animated && window?.isVisible == true && !MotionPreference.reduced {
                    CATransaction.setAnimationDuration(SafariMetrics.topEdgeTintAnimationDuration)
                    CATransaction.setAnimationTimingFunction(CAMediaTimingFunction(controlPoints: 0.25, 0.1, 0.25, 1.0))
                } else {
                    CATransaction.setDisableActions(true)
                }
                lightGV.layer?.opacity = targetLightOpacity
                darkGV.layer?.opacity = targetDarkOpacity
                CATransaction.commit()
            }
        }

        if disableHDR {
            HDRColorFactory.applyToolbarGlassHDRPolicy(disabled: true, recursivelyTo: layer)
        }
        ToolbarGlassHDRGuard.shared.syncWithSettings()

        CATransaction.begin()
        let crossfade = soft && !isStartPage && customVeilColor == nil &&
            (inkChanged || frostChanged || fixedHeaderChanged) && animated &&
            window != nil && !MotionPreference.reduced
        let tintDuration: TimeInterval = crossfade ? SafariMetrics.topEdgeTintAnimationDuration :
            (animated && !enteringNeutral && !MotionPreference.reduced ?
                (fixedHeaderChanged ? 0.09 : SafariMetrics.topEdgeTintAnimationDuration) : 0)
        // The sidebar and vertical rail have no web content beneath them.
        // Resolve the same opaque surface for both, including on first reveal.
        if !soft {
            softEdgeTopColor = nil
        } else if let customVeilColor {
            softEdgeTopColor = customVeilColor.withAlphaComponent(1)
        } else if let fixedHeaderColor {
            softEdgeTopColor = fixedHeaderColor.withAlphaComponent(1)
        } else if neutralFrost {
            if prefersLightInk, let source = sampledColor?.usingColorSpace(.sRGB) {
                let luma = 0.2126 * source.redComponent + 0.7152 * source.greenComponent + 0.0722 * source.blueComponent
                let gray = luma * (1 - strength)
                softEdgeTopColor = NSColor(srgbRed: gray, green: gray, blue: gray, alpha: 1)
            } else {
                softEdgeTopColor = softTint
            }
        } else {
            softEdgeTopColor = Self.interpolateSRGBColor(
                from: (sampledColor ?? softTint).withAlphaComponent(1),
                to: softTint, fraction: strength
            )
        }
        if verticalRailWidth > 0.5, let railColor = softEdgeTopColor {
            Self.applySideTint(railColor.cgColor, to: railFill, duration: tintDuration)
        }
        lastTintDuration = tintDuration
        CATransaction.setAnimationDuration(tintDuration)
        CATransaction.setAnimationTimingFunction(CAMediaTimingFunction(controlPoints: 0.25, 0.1, 0.25, 1.0))
        if tintDuration == 0 { CATransaction.setDisableActions(true) }
        backdropLayer?.opacity = 1
        fixedReflectionContainerLayer.opacity = 0
        fallbackEffectView?.alphaValue = refractive ? 0 : 1
        usesPageTint = soft && !neutralFrost && !hasFixed && customVeilColor == nil
        tintLayer.opacity = (refractive && !hasFixed) ? 0 : (usesPageTint && scrolling ? 0.28 : 1)
        // AppKit can disable implicit actions during a gesture. Use a separate
        // animation key so layout passes cannot replace a running crossfade.
        let visible = crossfade ? (tintLayer.presentation() ?? tintLayer) : nil
        let oldColors = visible?.colors
        let oldLocations = visible?.locations
        CATransaction.begin()
        if crossfade { CATransaction.setDisableActions(true) }
        tintLayer.colors = normColors
        tintLayer.locations = normLocations
        if crossfade, let oldColors, oldColors.count == normColors.count {
            let fade = CABasicAnimation(keyPath: "colors")
            fade.fromValue = oldColors
            fade.toValue = normColors
            fade.duration = tintDuration
            fade.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
            tintLayer.add(fade, forKey: "softEdgeTint")
            if let oldLocations, oldLocations.count == normLocations.count, oldLocations != normLocations {
                let stops = CABasicAnimation(keyPath: "locations")
                stops.fromValue = oldLocations
                stops.toValue = normLocations
                stops.duration = tintDuration
                stops.timingFunction = fade.timingFunction
                tintLayer.add(stops, forKey: "softEdgeStops")
            }
        } else if isStartPage || !soft || MotionPreference.reduced {
            tintLayer.removeAnimation(forKey: "softEdgeTint")
            tintLayer.removeAnimation(forKey: "softEdgeStops")
        }
        CATransaction.commit()
        let insetColor = (fixedHeaderColor ?? sampledColor)?.usingColorSpace(.sRGB)
        pageTopFill.isHidden = !soft || neutralFrost || customVeilColor != nil || (insetColor?.alphaComponent ?? 0) < 1
        pageTopFill.backgroundColor = insetColor?.cgColor
        lastPageOffset = nil
        updatePageOffset(pageOffset)
        CATransaction.commit()
    }

    static func applySideTint(_ color: CGColor, to layer: CALayer, duration: TimeInterval) {
        let key = "softEdgeSideTint"
        guard layer.backgroundColor != color else { return }
        let previous = layer.presentation()?.backgroundColor ?? layer.backgroundColor
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layer.backgroundColor = color
        if duration > 0, let previous {
            let fade = CABasicAnimation(keyPath: "backgroundColor")
            fade.fromValue = previous
            fade.toValue = color
            fade.duration = duration
            fade.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
            layer.add(fade, forKey: key)
        } else {
            layer.removeAnimation(forKey: key)
        }
        CATransaction.commit()
    }

    // MARK: - Layers

    private func buildLayers() {
        guard let root = layer else { return }
        pageTopFill.isHidden = true
        tintOverlayView.wantsLayer = true
        tintOverlayView.layer?.addSublayer(pageTopFill)
        if orientation == .left {
            tintLayer.startPoint = CGPoint(x: 0, y: 0.5)
            tintLayer.endPoint = CGPoint(x: 1, y: 0.5)
            liquidGlassMaskLayer.startPoint = CGPoint(x: 0, y: 0.5)
            liquidGlassMaskLayer.endPoint = CGPoint(x: 1, y: 0.5)
            backdropFadeMaskLayer.startPoint = CGPoint(x: 0, y: 0.5)
            backdropFadeMaskLayer.endPoint = CGPoint(x: 1, y: 0.5)
        } else {
            // Non-flipped layer space: y = 1 is the top of the view.
            tintLayer.startPoint = CGPoint(x: 0.5, y: 1)
            tintLayer.endPoint = CGPoint(x: 0.5, y: 0)
            liquidGlassMaskLayer.startPoint = CGPoint(x: 0.5, y: 1)
            liquidGlassMaskLayer.endPoint = CGPoint(x: 0.5, y: 0)
            backdropFadeMaskLayer.startPoint = CGPoint(x: 0.5, y: 1)
            backdropFadeMaskLayer.endPoint = CGPoint(x: 0.5, y: 0)
            fixedReflectionMaskLayer.startPoint = CGPoint(x: 0.5, y: 1)
            fixedReflectionMaskLayer.endPoint = CGPoint(x: 0.5, y: 0)
        }

        if let backdropClass = NSClassFromString("CABackdropLayer") as? CALayer.Type,
           let filterClass = NSClassFromString("CAFilter") as? NSObject.Type,
           filterClass.responds(to: NSSelectorFromString("filterWithType:")),
           let _ = filterClass.perform(NSSelectorFromString("filterWithType:"), with: "variableBlur")?
               .takeUnretainedValue() as? NSObject {
            let backdrop = backdropClass.init()
            if backdrop.responds(to: NSSelectorFromString("setWindowServerAware:")) {
                backdrop.setValue(true, forKey: "windowServerAware")
            }
            if backdrop.responds(to: NSSelectorFromString("setScale:")) {
                backdrop.setValue(0.5, forKey: "scale")
            }
            root.addSublayer(backdrop)
            backdropLayer = backdrop
            installLiquidGlassViewIfAvailable()
            tintOverlayView.wantsLayer = true
            tintOverlayView.layer?.masksToBounds = true
            tintOverlayView.layer?.addSublayer(tintLayer)
            addSubview(tintOverlayView)
            // Keep fixedReflectionContainerLayer hidden (unused: opacity was always 0) so WindowServer does not
            // maintain a second full-resolution scale=1.0 CABackdropLayer with displacementMap + gaussianBlur.
            fixedReflectionContainerLayer.isHidden = true
            fixedReflectionContainerLayer.opacity = 0
            isRefractiveGlassEnabled = BrowserSettings.shared.refractiveGlassToolbar
            updateBackdropFiltersForMode()
            return
        }

        // No private backdrop API: a standard material with the same fade.
        let effect = NSVisualEffectView()
        effect.translatesAutoresizingMaskIntoConstraints = false
        effect.material = .headerView
        effect.blendingMode = .withinWindow
        effect.state = .active
        effect.wantsLayer = true
        addSubview(effect)
        NSLayoutConstraint.activate([
            effect.leadingAnchor.constraint(equalTo: leadingAnchor),
            effect.trailingAnchor.constraint(equalTo: trailingAnchor),
            effect.topAnchor.constraint(equalTo: topAnchor),
            effect.bottomAnchor.constraint(equalTo: bottomAnchor)
        ])
        fallbackEffectView = effect
        installLiquidGlassViewIfAvailable()
        tintOverlayView.wantsLayer = true
        tintOverlayView.layer?.masksToBounds = true
        tintOverlayView.layer?.addSublayer(tintLayer)
        addSubview(tintOverlayView)
        updateBlurMask()
    }

    private func installLiquidGlassViewIfAvailable() {
        if #available(macOS 26.0, *) {
            // Keep immutable light & dark NSGlassEffectView siblings inside one masked container so
            // light<->dark transitions smoothly crossfade alpha at 120Hz instead of snapping/flashing
            // when mutating NSGlassEffectView.appearance in place.
            let host = PassthroughReflectionView()
            host.wantsLayer = true
            host.layer?.mask = liquidGlassMaskLayer
            host.isHidden = !BrowserSettings.shared.refractiveGlassToolbar

            let lightGV = NSGlassEffectView()
            lightGV.style = .clear
            lightGV.cornerRadius = Self.refractiveEdgeHeight
            lightGV.appearance = NSAppearance(named: .aqua)
            lightGV.wantsLayer = true
            lightGV.layer?.opacity = 1.0
            lightGV.isHidden = false
            host.addSubview(lightGV)

            let darkGV = NSGlassEffectView()
            darkGV.style = .clear
            darkGV.cornerRadius = Self.refractiveEdgeHeight
            darkGV.appearance = NSAppearance(named: .darkAqua)
            darkGV.wantsLayer = true
            darkGV.layer?.opacity = 0.0
            darkGV.isHidden = false
            host.addSubview(darkGV)

            addSubview(host)
            liquidGlassView = host
            liquidGlassLightView = lightGV
            liquidGlassDarkView = darkGV
            ToolbarGlassHDRGuard.shared.register(lightGV)
            ToolbarGlassHDRGuard.shared.register(darkGV)
        }
    }

    private func updateBackdropFiltersForMode() {
        guard let backdrop = backdropLayer,
              let filterClass = NSClassFromString("CAFilter") as? NSObject.Type,
              filterClass.responds(to: NSSelectorFromString("filterWithType:")) else {
            updateBlurMask()
            return
        }
        var filters: [NSObject] = []
        if isRefractiveGlassEnabled {
            // Tuned user profile: NSGlass(.clear) + Bipolar128 disp=6.5, chrom=3.98, blur=0, sat=1.98, tint=0, edge=40.
            if let disp = filterClass.perform(NSSelectorFromString("filterWithType:"), with: "displacementMap")?
                .takeUnretainedValue() as? NSObject {
                disp.setValue(Self.refractiveDisplacementAmount, forKey: "inputAmount")
                filters.append(disp)
            }
            if let chrom = filterClass.perform(NSSelectorFromString("filterWithType:"), with: "chromaticAberrationMap")?
                .takeUnretainedValue() as? NSObject {
                chrom.setValue(Self.refractiveChromaticAmount, forKey: "inputAmount")
                filters.append(chrom)
            }
            let frostRadius = BrowserSettings.shared.refractiveGlassFrost
            appliedRefractiveFrost = frostRadius
            if frostRadius > 0.05,
               let blur = filterClass.perform(NSSelectorFromString("filterWithType:"), with: "variableBlur")?
                   .takeUnretainedValue() as? NSObject {
                blur.setValue(frostRadius, forKey: "inputRadius")
                blur.setValue(true, forKey: "inputNormalizeEdges")
                filters.append(blur)
            }
            if let saturate = filterClass.perform(NSSelectorFromString("filterWithType:"), with: "colorSaturate")?
                .takeUnretainedValue() as? NSObject {
                saturate.setValue(Self.refractiveSaturationAmount, forKey: "inputAmount")
                filters.append(saturate)
            }
            let disableHDR = BrowserSettings.shared.disableToolbarGlassHDR
            appliedDisableToolbarGlassHDR = disableHDR
            if disableHDR,
               let sdrNorm = filterClass.perform(NSSelectorFromString("filterWithType:"), with: "sdrNormalize")?
                .takeUnretainedValue() as? NSObject {
                // Clamp extended-range colorSaturate overshoot and any underlying HDR backdrop strictly to SDR (<= 1.0).
                sdrNorm.setValue(1.0, forKey: "inputClamp")
                sdrNorm.setValue(true, forKey: "inputClampPreserveHue")
                filters.append(sdrNorm)
            }
            if backdrop.responds(to: NSSelectorFromString("setReducesCaptureBitDepth:")) {
                backdrop.setValue(disableHDR, forKey: "reducesCaptureBitDepth")
            }
            backdrop.mask = backdropFadeMaskLayer
        } else {
            appliedDisableToolbarGlassHDR = false
            if backdrop.responds(to: NSSelectorFromString("setReducesCaptureBitDepth:")) {
                backdrop.setValue(false, forKey: "reducesCaptureBitDepth")
            }
            // One downsampled blur, feathered by the compositor without a radius map.
            if let blur = filterClass.perform(NSSelectorFromString("filterWithType:"), with: "gaussianBlur")?
                .takeUnretainedValue() as? NSObject {
                blur.setValue(isSoftEdgeEnabled ? Self.softEdgeBlurRadius : Self.blurRadius, forKey: "inputRadius")
                blur.setValue(true, forKey: "inputNormalizeEdges")
                filters.append(blur)
            }
            if isSoftEdgeEnabled,
               let desaturate = filterClass.perform(NSSelectorFromString("filterWithType:"), with: "colorSaturate")?
                .takeUnretainedValue() as? NSObject {
                desaturate.setValue(neutralFrost ? 0.0 : 1.0, forKey: "inputAmount")
                filters.append(desaturate)
            }
            backdrop.mask = nil
        }
        backdrop.filters = filters
        if backdrop.responds(to: NSSelectorFromString("setScale:")) {
            backdrop.setValue(isRefractiveGlassEnabled ? 1.0 : 0.5, forKey: "scale")
        }
        builtForExtent = -1
        updateBlurMask()
    }

    /// Updates blur mask, 2D bipolar refraction map, and smooth edge alpha masks so glass
    /// seamlessly disappears into the webview over the fade zone.
    private func updateBlurMask() {
        let isLeft = (orientation == .left)
        let activeEdge: Double = isLeft ? 24.0 : (isRefractiveGlassEnabled ? Double(Self.refractiveEdgeHeight) : Double(Self.edgeHeight))
        let minExtent: Double = isLeft ? 68.0 : (isRefractiveGlassEnabled ? Double(Self.refractiveTotalHeight) : Double(Self.totalHeight))
        let rawExtent = isLeft ? bounds.width : bounds.height
        let extent = Double(max(Double(rawExtent), minExtent))
        builtForExtent = rawExtent
        builtForSize = bounds.size

        let verticalSoft = isSoftEdgeEnabled && !isLeft && verticalRailWidth > 0.5
        if verticalSoft {
            let seam = max(0, bounds.height - topBarHeight)
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            if railFill.superlayer == nil { tintOverlayView.layer?.addSublayer(railFill) }
            railFill.frame = CGRect(x: railFill.frame.minX, y: 0, width: verticalRailWidth, height: seam)
            if hasFixedHeader {
                // A stretched bitmap can expose a row of unblurred pixels.
                // Clip both surfaces to the exact same toolbar rectangle.
                for mask in [dockedBlurMask, dockedTintMask] {
                    mask.frame = CGRect(x: 0, y: seam, width: bounds.width, height: bounds.height - seam)
                    mask.backgroundColor = NSColor.black.cgColor
                }
                backdropLayer?.mask = dockedBlurMask
                fallbackEffectView?.layer?.mask = dockedBlurMask
                tintLayer.mask = dockedTintMask
                CATransaction.commit()
                return
            }
            CATransaction.commit()
        } else if railFill.superlayer != nil {
            setRailSlideOffset(0)
            railFill.removeFromSuperlayer()
        }

        // Unified L-shape mode when Vertical tab rail is visible: ONE single glass surface covers
        // both the top toolbar (matching Compact layout's exact solid/fade profile) and the left rail (`0 ..< verticalRailWidth`).
        if !isLeft && verticalRailWidth > 0.5 && bounds.width > 1 && bounds.height > 1 {
            let w = Double(bounds.width)
            let h = Double(bounds.height)
            let topSeam = Double(topBarHeight) + ((isRefractiveGlassEnabled && hasFixedHeader) ? Double(Self.refractiveContentClearance) : 0.0)
            let topFade: Double = if isRefractiveGlassEnabled {
                hasFixedHeader ? min(14.0, max(0.0, topSeam - 1.0)) : activeEdge
            } else if isSoftEdgeEnabled {
                hasFixedHeader ? 0.0 : min(Self.softEdgeFadeHeight, max(0.0, topSeam - 1.0))
            } else {
                0.0
            }
            let topTotal = (isRefractiveGlassEnabled && !hasFixedHeader) ? (topSeam + topFade) : topSeam
            let railW = Double(verticalRailWidth)
            let o = Double(Self.liquidGlassOverhang)
            let leftFade = 0.0

            let backdropMask = Self.makeLShapeAlphaMaskImage(
                width: w, height: h,
                topH: topTotal, railW: railW,
                topFade: hasFixedHeader ? 0.0 : topFade, leftFade: leftFade,
                offsetX: 0, offsetY: 0,
                canvasW: w, canvasH: h
            )
            let tintMask = backdropMask
            let liquidMask = Self.makeLShapeAlphaMaskImage(
                width: w, height: h,
                topH: topTotal, railW: railW,
                topFade: topFade, leftFade: leftFade,
                offsetX: o, offsetY: 0,
                canvasW: w + o * 2.0, canvasH: h + o
            )
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            lShapeBackdropMaskLayer.frame = bounds
            lShapeBackdropMaskLayer.contents = backdropMask
            lShapeBackdropMaskLayer.contentsGravity = .resize
            lShapeTintMaskLayer.frame = bounds
            lShapeTintMaskLayer.contents = tintMask
            lShapeTintMaskLayer.contentsGravity = .resize
            lShapeLiquidMaskLayer.frame = NSRect(origin: .zero, size: NSSize(width: bounds.width + Self.liquidGlassOverhang * 2, height: bounds.height + Self.liquidGlassOverhang))
            lShapeLiquidMaskLayer.contents = liquidMask
            lShapeLiquidMaskLayer.contentsGravity = .resize
            backdropLayer?.mask = lShapeBackdropMaskLayer
            liquidGlassView?.layer?.mask = lShapeLiquidMaskLayer
            tintLayer.mask = isSoftEdgeEnabled ? nil : lShapeTintMaskLayer
            fallbackEffectView?.layer?.mask = lShapeBackdropMaskLayer
            CATransaction.commit()

            if let backdrop = backdropLayer {
                if isRefractiveGlassEnabled {
                    if let lens = Self.makeLShapeRefractionMapImage(
                        width: w, height: h, topH: topTotal, railW: railW, topFade: topFade, leftFade: leftFade
                    ) {
                        backdrop.setValue(lens, forKeyPath: "filters.displacementMap.inputMaskImage")
                        backdrop.setValue(lens, forKeyPath: "filters.chromaticAberrationMap.inputMaskImage")
                    }
                    let blurRadius = hasFixedHeader ? appliedRefractiveFrost : max(appliedRefractiveFrost, 12.0)
                    if blurRadius > 0.05 {
                        let blurImg = (appliedRefractiveFrost > 0.05 || hasFixedHeader)
                            ? backdropMask
                            : Self.makeLShapeBottomFuzzyMaskImage(width: w, height: h, topH: topTotal, railW: railW)
                        if let blurImg {
                            backdrop.setValue(blurImg, forKeyPath: "filters.variableBlur.inputMaskImage")
                        }
                    }
                }
            }
            return
        }

        // Standard top-only (Compact / Separate) mode: restore 1D gradient masks.
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        backdropLayer?.mask = (isRefractiveGlassEnabled || isSoftEdgeEnabled) ? backdropFadeMaskLayer : nil
        fallbackEffectView?.layer?.mask = isSoftEdgeEnabled ? backdropFadeMaskLayer : nil
        liquidGlassView?.layer?.mask = liquidGlassMaskLayer
        tintLayer.mask = nil
        CATransaction.commit()
        if isSoftEdgeEnabled {
            // A translucent header needs the blurred backdrop all the way to its seam.
            let fade = min(extent, Self.softEdgeFadeHeight)
            var locations: [NSNumber] = [0]
            var colors = [NSColor.white.cgColor]
            for index in 0...10 {
                let u = Double(index) / 10
                locations.append(NSNumber(value: 1 - fade * (1 - u) / extent))
                colors.append(NSColor.white.withAlphaComponent(hasFixedHeader ? 1 : Self.quinticFalloff(u)).cgColor)
            }
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            backdropFadeMaskLayer.locations = locations
            backdropFadeMaskLayer.colors = colors
            CATransaction.commit()
            return
        }

        if isRefractiveGlassEnabled {
            var locs: [NSNumber] = []
            var maskColors: [CGColor] = []
            let baseSolidEnd = max(0.0, extent - activeEdge)
            let solidEnd = (!isLeft && hasFixedHeader)
                ? min(extent, baseSolidEnd + Double(Self.refractiveContentClearance))
                : baseSolidEnd
            var glassLocs: [NSNumber] = []
            var glassMaskColors: [CGColor] = []
            if !isLeft && hasFixedHeader {
                // Keep `backdropLayer` (including user Frost `variableBlur`) active right up to `solidEnd - 0.02`
                // so scrolling text/thumbnails stay smoothly blurred all the way to the fixed-bar seam instead of
                // turning sharp in the clearance gap, then cut cleanly to 0 at `solidEnd + 0.02` (zero 1px bleed).
                // Fade `NSGlassEffectView` out over the last 16pt so its glass rim never leaves a line at the seam.
                let seamBefore = min(1.0, max(0.0, solidEnd - 0.02) / extent)
                let seamAfter = min(1.0, (solidEnd + 0.02) / extent)
                locs = [0.0, NSNumber(value: seamBefore), NSNumber(value: seamAfter), 1.0]
                maskColors = [
                    NSColor.white.cgColor,
                    NSColor.white.cgColor,
                    NSColor.clear.cgColor,
                    NSColor.clear.cgColor
                ]
                let seamStop = max(0.0, solidEnd - 0.02)
                let fadeStart = max(0.0, seamStop - 16.0)
                glassLocs = [0.0, NSNumber(value: fadeStart / extent)]
                glassMaskColors = [NSColor.white.cgColor, NSColor.white.cgColor]
                let fadeSteps = 10
                for s in 1...fadeSteps {
                    let frac = Double(s) / Double(fadeSteps)
                    let yPos = fadeStart + frac * (seamStop - fadeStart)
                    glassLocs.append(NSNumber(value: min(1.0, yPos / extent)))
                    glassMaskColors.append(NSColor.white.withAlphaComponent(CGFloat(Self.quinticFalloff(frac))).cgColor)
                }
                glassLocs.append(1.0)
                glassMaskColors.append(NSColor.clear.cgColor)
            } else {
                let stops = 24
                for i in 0..<stops {
                    let u = Double(i) / Double(stops - 1)
                    let pos = u * extent
                    let alpha: Double = (pos <= solidEnd) ? 1.0 : Self.quinticFalloff((pos - solidEnd) / max(1.0, activeEdge))
                    locs.append(NSNumber(value: u))
                    maskColors.append(NSColor.white.withAlphaComponent(CGFloat(alpha)).cgColor)
                }
                glassLocs = locs
                glassMaskColors = maskColors
            }

            let expandedSize = isLeft
                ? NSSize(width: bounds.width, height: bounds.height + Self.liquidGlassOverhang * 2)
                : NSSize(width: bounds.width + Self.liquidGlassOverhang * 2, height: bounds.height)
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            liquidGlassMaskLayer.frame = NSRect(origin: .zero, size: expandedSize)
            liquidGlassMaskLayer.locations = glassLocs
            liquidGlassMaskLayer.colors = glassMaskColors
            backdropFadeMaskLayer.frame = bounds
            backdropFadeMaskLayer.locations = locs
            backdropFadeMaskLayer.colors = maskColors
            if !isLeft, let reflBackdrop = fixedReflectionBackdropLayer {
                let seamY = max(1.0, extent - activeEdge)
                let bandH = min(34.0, seamY)
                let bandStart = max(0.0, seamY - bandH)
                var reflLocs: [NSNumber] = [0.0, NSNumber(value: bandStart / extent)]
                var reflColors: [CGColor] = [NSColor.clear.cgColor, NSColor.clear.cgColor]
                let rampSteps = 10
                for s in 1...rampSteps {
                    let frac = Double(s) / Double(rampSteps)
                    let yPos = bandStart + frac * bandH
                    // Smooth ease-in from 0 at top of reflection band to 1.0 right at the fixed bar seam
                    let eased = 1.0 - Self.quinticFalloff(frac)
                    reflLocs.append(NSNumber(value: min(1.0, yPos / extent)))
                    reflColors.append(NSColor.white.withAlphaComponent(CGFloat(eased)).cgColor)
                }
                let afterSeam = min(1.0, (seamY + 0.5) / extent)
                reflLocs.append(NSNumber(value: afterSeam))
                reflColors.append(NSColor.clear.cgColor)
                reflLocs.append(1.0)
                reflColors.append(NSColor.clear.cgColor)

                fixedReflectionContainerLayer.frame = bounds
                reflBackdrop.frame = bounds
                fixedReflectionMaskLayer.frame = bounds
                fixedReflectionMaskLayer.locations = reflLocs
                fixedReflectionMaskLayer.colors = reflColors
                if let reflMap = Self.makeFixedReflectionMapImage(viewHeight: extent, seamY: seamY) {
                    reflBackdrop.setValue(reflMap, forKeyPath: "filters.displacementMap.inputMaskImage")
                }
            }
            CATransaction.commit()
        }

        if let backdrop = backdropLayer {
            if isRefractiveGlassEnabled {
                let baseSolidEnd = max(0.0, extent - activeEdge)
                let fixedSeamEnd = (!isLeft && hasFixedHeader)
                    ? min(extent, baseSolidEnd + Double(Self.refractiveContentClearance))
                    : extent
                let lens: CGImage?
                if !isLeft && hasFixedHeader {
                    // Ease refraction displacement smoothly to 0 before the fixed-bar seam so scrolled
                    // content aligns 1:1 geometrically with pixels beneath the translucent/opaque fixed bar.
                    lens = Self.makeRefractionMapImage(
                        viewHeight: extent,
                        edgeHeight: activeEdge,
                        solidEndOverride: max(1.0, fixedSeamEnd - 22.0),
                        fadeEndOverride: max(2.0, fixedSeamEnd - 4.0),
                        isLeftEdge: false
                    )
                } else {
                    lens = Self.makeRefractionMapImage(viewHeight: extent, edgeHeight: activeEdge, isLeftEdge: isLeft)
                }
                if let lens {
                    backdrop.setValue(lens, forKeyPath: "filters.displacementMap.inputMaskImage")
                    backdrop.setValue(lens, forKeyPath: "filters.chromaticAberrationMap.inputMaskImage")
                }
                if appliedRefractiveFrost > 0.05 {
                    let blurMask: CGImage?
                    if !isLeft && hasFixedHeader {
                        blurMask = Self.makeMaskImage(
                            viewHeight: extent,
                            edgeHeight: activeEdge,
                            solidEndOverride: fixedSeamEnd,
                            fadeEndOverride: min(extent, fixedSeamEnd + 0.5),
                            isLeftEdge: false
                        )
                    } else {
                        blurMask = Self.makeMaskImage(viewHeight: extent, edgeHeight: activeEdge, isLeftEdge: isLeft)
                    }
                    if let blurMask {
                        backdrop.setValue(blurMask, forKeyPath: "filters.variableBlur.inputMaskImage")
                    }
                }
            }
        } else if let effect = fallbackEffectView {
            if !isRefractiveGlassEnabled && !isLeft {
                effect.layer?.mask = nil
            } else {
                let maskLayer = CAGradientLayer()
                maskLayer.startPoint = isLeft ? CGPoint(x: 0, y: 0.5) : CGPoint(x: 0.5, y: 1)
                maskLayer.endPoint = isLeft ? CGPoint(x: 1, y: 0.5) : CGPoint(x: 0.5, y: 0)
                let stops = 12
                maskLayer.locations = (0..<stops).map { NSNumber(value: Double($0) / Double(stops - 1)) }
                maskLayer.colors = (0..<stops).map {
                    NSColor.white.withAlphaComponent(CGFloat(Self.profile(atY: Double($0) / Double(stops - 1) * extent, viewHeight: extent, edgeHeight: activeEdge))).cgColor
                }
                maskLayer.frame = effect.bounds
                effect.layer?.mask = maskLayer
            }
        }
    }

    static func makeRefractionMapImage(viewHeight h: Double, edgeHeight edge: Double = Double(refractiveEdgeHeight), solidEndOverride: Double? = nil, fadeEndOverride: Double? = nil, rows: Int = 128, isLeftEdge: Bool = false) -> CGImage? {
        let cols = 128
        let fadeEnd = fadeEndOverride ?? h
        let solidEnd = solidEndOverride ?? max(1.0, fadeEnd - edge)
        let fadeSpan = max(1.0, fadeEnd - solidEnd)
        var pixels = [UInt8](repeating: 128, count: rows * cols * 4)
        for row in 0..<rows {
            for col in 0..<cols {
                let primaryFrac = isLeftEdge ? (Double(col) / Double(cols - 1)) : (Double(row) / Double(rows - 1))
                let crossFrac = isLeftEdge ? (Double(row) / Double(rows - 1)) : (Double(col) / Double(cols - 1))
                let pos = primaryFrac * h
                let fade: Double
                if pos <= solidEnd {
                    fade = 1.0
                } else if pos >= fadeEnd {
                    fade = 0.0
                } else {
                    fade = quinticFalloff((pos - solidEnd) / fadeSpan)
                }
                let t = min(1.0, max(0.0, pos / solidEnd))
                let basePrimary = (cos(t * .pi) * refractiveVerticalCurve + sin(t * .pi * 2.0) * 0.22) * fade
                let edgeCross = sin(crossFrac * .pi)
                let nCross = max(-1.0, min(1.0, sin(crossFrac * .pi * refractiveRippleFrequency + t * .pi) * refractiveRippleStrength * edgeCross * fade))
                let nPrimary = max(-1.0, min(1.0, basePrimary + cos(crossFrac * .pi * 4.0) * (refractiveRippleStrength * 0.3) * edgeCross * fade))
                let nx = isLeftEdge ? nPrimary : nCross
                let ny = isLeftEdge ? nCross : nPrimary
                let idx = (row * cols + col) * 4
                pixels[idx] = UInt8(max(0, min(255, Int((128.0 + nx * 127.0).rounded()))))
                pixels[idx + 1] = UInt8(max(0, min(255, Int((128.0 + ny * 127.0).rounded()))))
                pixels[idx + 2] = 128
                pixels[idx + 3] = 255
            }
        }
        guard let provider = CGDataProvider(data: Data(pixels) as CFData) else { return nil }
        return CGImage(width: cols, height: rows, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: cols * 4,
                       space: CGColorSpaceCreateDeviceRGB(),
                       bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
                       provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
    }

    /// Maximum downward sample shift (in points) for reflecting a docked fixed header upward into the toolbar.
    static let fixedReflectionMaxShift: Double = 72.0

    /// Generates a 1×128 vertical displacement map that reflects pixels from below `seamY` (the docked fixed header)
    /// upward onto the bottom edge of the toolbar (`y < seamY`). In WindowServer top-left texture space, `+Y` shifts downward.
    static func makeFixedReflectionMapImage(viewHeight h: Double, seamY: Double, rows: Int = 128) -> CGImage? {
        var pixels = [UInt8](repeating: 128, count: rows * 4)
        let maxBelow = max(4.0, h - seamY - 4.0)
        for row in 0..<rows {
            let y = Double(row) / Double(rows - 1) * h
            var ny = 0.0
            if y < seamY {
                let d = seamY - y
                // Mirror y = seamY - d -> sample at seamY + min(d, maxBelow), so downward shift = d + min(d, maxBelow)
                let shiftDown = min(fixedReflectionMaxShift, d + min(d, maxBelow))
                ny = shiftDown / fixedReflectionMaxShift
            }
            pixels[row * 4] = 128
            pixels[row * 4 + 1] = UInt8(max(0, min(255, Int((128.0 + ny * 127.0).rounded()))))
            pixels[row * 4 + 2] = 128
            pixels[row * 4 + 3] = 255
        }
        guard let provider = CGDataProvider(data: Data(pixels) as CFData) else { return nil }
        return CGImage(width: 1, height: rows, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: 4,
                       space: CGColorSpaceCreateDeviceRGB(),
                       bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
                       provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
    }

    static func makeLShapeAlphaMaskImage(
        width w: Double, height h: Double,
        topH: Double, railW: Double,
        topFade: Double, leftFade: Double,
        offsetX: Double, offsetY: Double,
        canvasW: Double, canvasH: Double,
        dim: Int = 512
    ) -> CGImage? {
        var pixels = [UInt8](repeating: 0, count: dim * dim * 4)
        let topSolid = max(0.0, topH - topFade)
        let leftSolid = max(0.0, railW - leftFade)
        for row in 0..<dim {
            let cy = (Double(row) + 0.5) / Double(dim) * canvasH
            let y = cy - offsetY
            let aTop: Double
            if y < 0 || y >= topH {
                aTop = (y < 0) ? 1.0 : 0.0
            } else if topFade <= 0.5 || y <= topSolid {
                aTop = 1.0
            } else {
                aTop = quinticFalloff((y - topSolid) / topFade)
            }
            for col in 0..<dim {
                let cx = (Double(col) + 0.5) / Double(dim) * canvasW
                let x = cx - offsetX
                let aLeft: Double
                if x < 0 || x >= railW {
                    aLeft = (x < 0) ? 1.0 : 0.0
                } else if leftFade <= 0.5 || x <= leftSolid {
                    aLeft = 1.0
                } else {
                    aLeft = quinticFalloff((x - leftSolid) / leftFade)
                }
                let a = (y > h) ? 0.0 : max(aTop, aLeft)
                let v = UInt8(max(0, min(255, Int((a * 255.0).rounded()))))
                let idx = (row * dim + col) * 4
                pixels[idx] = v
                pixels[idx + 1] = v
                pixels[idx + 2] = v
                pixels[idx + 3] = v
            }
        }
        guard let provider = CGDataProvider(data: Data(pixels) as CFData) else { return nil }
        return CGImage(width: dim, height: dim, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: dim * 4,
                       space: CGColorSpaceCreateDeviceRGB(),
                       bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
                       provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
    }

    static func makeLShapeRefractionMapImage(
        width w: Double, height h: Double,
        topH: Double, railW: Double,
        topFade: Double, leftFade: Double,
        dim: Int = 512
    ) -> CGImage? {
        var pixels = [UInt8](repeating: 128, count: dim * dim * 4)
        let topSolid = max(1.0, topH - topFade)
        let leftSolid = max(1.0, railW - leftFade)
        for row in 0..<dim {
            let y = (Double(row) + 0.5) / Double(dim) * h
            let fTop: Double = (y >= topH) ? 0.0 : ((topFade <= 0.5 || y <= topSolid) ? 1.0 : quinticFalloff((y - topSolid) / topFade))
            let ty = min(1.0, max(0.0, y / topSolid))
            let baseY = (cos(ty * .pi) * refractiveVerticalCurve + sin(ty * .pi * 2.0) * 0.22) * fTop
            let vNorm = Double(row) / Double(dim - 1)
            let edgeY = sin(vNorm * .pi)
            for col in 0..<dim {
                let x = (Double(col) + 0.5) / Double(dim) * w
                let fLeft: Double = (x >= railW) ? 0.0 : ((leftFade <= 0.5 || x <= leftSolid) ? 1.0 : quinticFalloff((x - leftSolid) / leftFade))
                if fTop <= 0.001 && fLeft <= 0.001 {
                    let idx = (row * dim + col) * 4
                    pixels[idx] = 128; pixels[idx + 1] = 128; pixels[idx + 2] = 128; pixels[idx + 3] = 255
                    continue
                }
                let uNorm = Double(col) / Double(dim - 1)
                let edgeX = sin(uNorm * .pi)
                let tx = min(1.0, max(0.0, x / leftSolid))
                let baseX = (cos(tx * .pi) * refractiveVerticalCurve + sin(tx * .pi * 2.0) * 0.22) * fLeft
                let nxTop = sin(uNorm * .pi * refractiveRippleFrequency + ty * .pi) * refractiveRippleStrength * edgeX * fTop
                let nyTop = baseY + cos(uNorm * .pi * 4.0) * (refractiveRippleStrength * 0.3) * edgeX * fTop
                let nxLeft = baseX + cos(vNorm * .pi * 4.0) * (refractiveRippleStrength * 0.3) * edgeY * fLeft
                let nyLeft = sin(vNorm * .pi * refractiveRippleFrequency + tx * .pi) * refractiveRippleStrength * edgeY * fLeft
                let nx = max(-1.0, min(1.0, nxTop + nxLeft))
                let ny = max(-1.0, min(1.0, nyTop + nyLeft))
                let idx = (row * dim + col) * 4
                pixels[idx] = UInt8(max(0, min(255, Int((128.0 + nx * 127.0).rounded()))))
                pixels[idx + 1] = UInt8(max(0, min(255, Int((128.0 + ny * 127.0).rounded()))))
                pixels[idx + 2] = 128
                pixels[idx + 3] = 255
            }
        }
        guard let provider = CGDataProvider(data: Data(pixels) as CFData) else { return nil }
        return CGImage(width: dim, height: dim, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: dim * 4,
                       space: CGColorSpaceCreateDeviceRGB(),
                       bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
                       provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
    }

    /// 1D vertical mask for non-fixed pages: keeps the upper toolbar crystal-clear refractive glass and
    /// applies a soft fuzzy frosted blur band along the bottom edge fading smoothly to 0 into the page.
    static func makeBottomFuzzyBlurMaskImage(viewHeight h: Double, edgeHeight edge: Double, rows: Int = 128) -> CGImage? {
        let solidEnd = max(0.0, h - edge)
        let rampInStart = max(0.0, solidEnd - 18.0)
        var pixels = [UInt8](repeating: 0, count: rows * 4)
        for i in 0..<rows {
            let y = Double(i) / Double(rows - 1) * h
            let p: Double
            if y < rampInStart {
                p = 0.0
            } else if y <= solidEnd {
                p = 1.0 - quinticFalloff((y - rampInStart) / max(1.0, solidEnd - rampInStart))
            } else {
                p = quinticFalloff((y - solidEnd) / max(1.0, edge))
            }
            let v = UInt8(max(0, min(255, Int((p * 255.0).rounded()))))
            pixels[i * 4] = v; pixels[i * 4 + 1] = v; pixels[i * 4 + 2] = v; pixels[i * 4 + 3] = v
        }
        guard let provider = CGDataProvider(data: Data(pixels) as CFData) else { return nil }
        return CGImage(width: 1, height: rows, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: 4,
                       space: CGColorSpaceCreateDeviceRGB(),
                       bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
                       provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
    }

    /// 2D L-shape fuzzy bottom/right edge blur mask for Vertical tab layout on non-fixed pages.
    static func makeLShapeBottomFuzzyMaskImage(width w: Double, height h: Double, topH: Double, railW: Double, dim: Int = 256) -> CGImage? {
        var pixels = [UInt8](repeating: 0, count: dim * dim * 4)
        let topStart = max(0.0, topH - 22.0)
        let topPeak = max(0.0, topH - 8.0)
        let leftStart = max(0.0, railW - 14.0)
        let leftPeak = max(0.0, railW - 5.0)
        for row in 0..<dim {
            let y = (Double(row) + 0.5) / Double(dim) * h
            let bTop: Double
            if y < topStart || y >= topH { bTop = 0.0 }
            else if y <= topPeak { bTop = 1.0 - quinticFalloff((y - topStart) / max(1.0, topPeak - topStart)) }
            else { bTop = quinticFalloff((y - topPeak) / max(1.0, topH - topPeak)) }
            for col in 0..<dim {
                let x = (Double(col) + 0.5) / Double(dim) * w
                let bLeft: Double
                if x < leftStart || x >= railW { bLeft = 0.0 }
                else if x <= leftPeak { bLeft = 1.0 - quinticFalloff((x - leftStart) / max(1.0, leftPeak - leftStart)) }
                else { bLeft = quinticFalloff((x - leftPeak) / max(1.0, railW - leftPeak)) }
                let p = max(bTop, bLeft)
                let v = UInt8(max(0, min(255, Int((p * 255.0).rounded()))))
                let idx = (row * dim + col) * 4
                pixels[idx] = v; pixels[idx + 1] = v; pixels[idx + 2] = v; pixels[idx + 3] = v
            }
        }
        guard let provider = CGDataProvider(data: Data(pixels) as CFData) else { return nil }
        return CGImage(width: dim, height: dim, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: dim * 4,
                       space: CGColorSpaceCreateDeviceRGB(),
                       bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
                       provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
    }

    static func makeMaskImage(viewHeight h: Double, edgeHeight edge: Double = Double(edgeHeight), solidEndOverride: Double? = nil, fadeEndOverride: Double? = nil, rows: Int = 128, isLeftEdge: Bool = false) -> CGImage? {
        let fadeEnd = fadeEndOverride ?? h
        let solidEnd = solidEndOverride ?? max(0.0, fadeEnd - edge)
        let fadeSpan = max(0.0, fadeEnd - solidEnd)
        var pixels = [UInt8](repeating: 0, count: rows * 4)
        for i in 0..<rows {
            let pos = Double(i) / Double(rows - 1) * h
            let p: Double
            if pos <= solidEnd {
                p = 1.0
            } else if fadeSpan <= 0.5 || pos >= fadeEnd {
                p = 0.0
            } else {
                p = quinticFalloff((pos - solidEnd) / fadeSpan)
            }
            let v = UInt8((p * 255).rounded())
            pixels[i * 4] = v
            pixels[i * 4 + 1] = v
            pixels[i * 4 + 2] = v
            pixels[i * 4 + 3] = v
        }
        guard let provider = CGDataProvider(data: Data(pixels) as CFData) else { return nil }
        let width = isLeftEdge ? rows : 1
        let height = isLeftEdge ? 1 : rows
        return CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: width * 4,
                       space: CGColorSpaceCreateDeviceRGB(),
                       bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
                       provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
    }
}

private final class PassthroughReflectionView: NSView {
    override func hitTest(_ point: NSPoint) -> NSView? { nil }
}
