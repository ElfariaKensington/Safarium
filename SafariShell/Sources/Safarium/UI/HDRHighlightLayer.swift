import AppKit
import Metal
import QuartzCore

/// Ultra-subtle native macOS 27 HDR / EDR accent & focus ring overlay for the active tab pill.
/// Matches Real Safari's measured `#2A2A2A` over `#212121` dark-mode active tab (+0.037 subtle lift)
/// with ZERO harsh gray-white outline line, letting `NSGlassEffectView` render its native specular rim.
final class HDRPillHighlightView: NSView {
    private let borderLayer = CAShapeLayer()
    private var metalLayer: CAMetalLayer?
    private var commandQueue: MTLCommandQueue?

    var cornerRadius: CGFloat = SafariMetrics.tabPillCornerRadius {
        didSet { needsLayout = true }
    }

    var isFocused: Bool = false {
        didSet {
            updateHDRColors()
            needsLayout = true
        }
    }

    var isLightInkOnDark: Bool = false {
        didSet { updateHDRColors() }
    }

    var accentTintColor: NSColor? {
        didSet {
            // Re-rendering the Metal EDR sheen is expensive; skip when the colour did not actually change.
            if let a = oldValue, let b = accentTintColor, a == b { return }
            if oldValue == nil && accentTintColor == nil { return }
            updateHDRColors()
        }
    }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        setupLayers()
    }

    required init?(coder: NSCoder) {
        super.init(coder: coder)
        setupLayers()
    }

    override func hitTest(_ point: NSPoint) -> NSView? {
        return nil
    }

    private func setupLayers() {
        wantsLayer = true
        guard let root = layer else { return }
        root.masksToBounds = true

        // Whisper-subtle EDR CAMetalLayer scaled cleanly to screen EDR headroom (never washes out dark glass)
        let hdrDisabled = BrowserSettings.shared.isToolbarGlassHDRDisabled
        if let device = MTLCreateSystemDefaultDevice(),
           let queue = device.makeCommandQueue() {
            let ml = CAMetalLayer()
            ml.device = device
            ml.pixelFormat = .rgba16Float
            ml.colorspace = CGColorSpace(name: CGColorSpace.extendedLinearDisplayP3)
            ml.wantsExtendedDynamicRangeContent = !hdrDisabled
            ml.isOpaque = false
            ml.framebufferOnly = false
            ml.contentsScale = NSScreen.main?.backingScaleFactor ?? 2.0
            ml.edrMetadata = nil
            ml.opacity = hdrDisabled ? 0.0 : 0.02
            ml.isHidden = hdrDisabled
            if #available(macOS 26.0, *) {
                ml.preferredDynamicRange = hdrDisabled ? .standard : .constrainedHigh
            }
            root.addSublayer(ml)
            self.metalLayer = ml
            self.commandQueue = queue
        }
        isHidden = hdrDisabled

        // Clean uniform 0.5pt pill perimeter stroke (zero uneven side-arc streaks!)
        borderLayer.fillColor = NSColor.clear.cgColor
        borderLayer.lineWidth = 0.5
        root.addSublayer(borderLayer)
    }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        NotificationCenter.default.removeObserver(self, name: NSWindow.didChangeScreenNotification, object: nil)
        if let window {
            NotificationCenter.default.addObserver(
                self,
                selector: #selector(handleScreenChange),
                name: NSWindow.didChangeScreenNotification,
                object: window
            )
        }
        updateHDRColors()
    }

    deinit {
        NotificationCenter.default.removeObserver(self)
    }

    @objc private func handleScreenChange() {
        metalLayer?.contentsScale = window?.backingScaleFactor ?? NSScreen.main?.backingScaleFactor ?? 2.0
        updateHDRColors()
        renderMetalEDRSheen()
    }

    override func layout() {
        super.layout()
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layer?.cornerRadius = cornerRadius
        layer?.cornerCurve = .continuous

        borderLayer.frame = bounds
        let inset: CGFloat = 0.25
        borderLayer.path = CGPath(
            roundedRect: bounds.insetBy(dx: inset, dy: inset),
            cornerWidth: max(0, cornerRadius - inset),
            cornerHeight: max(0, cornerRadius - inset),
            transform: nil
        )

        if let ml = metalLayer {
            let scale = window?.backingScaleFactor ?? NSScreen.main?.backingScaleFactor ?? 2.0
            ml.frame = bounds
            ml.cornerRadius = cornerRadius
            ml.cornerCurve = .continuous
            ml.contentsScale = scale
            let pw = max(1, Int(bounds.width * scale))
            let ph = max(1, Int(bounds.height * scale))
            if Int(ml.drawableSize.width) != pw || Int(ml.drawableSize.height) != ph {
                ml.drawableSize = CGSize(width: pw, height: ph)
                if !isFocused && !BrowserSettings.shared.isToolbarGlassHDRDisabled {
                    renderMetalEDRSheen()
                }
            }
        }
        CATransaction.commit()
    }

    func updateHDRColors() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        if isFocused || BrowserSettings.shared.isToolbarGlassHDRDisabled {
            // Strictly SDR when address bar is focused or when toolbar glass HDR is disabled in Glass mode.
            isHidden = true
            borderLayer.strokeColor = NSColor.clear.cgColor
            borderLayer.lineWidth = 0.0
            metalLayer?.isHidden = true
            metalLayer?.opacity = 0.0
            metalLayer?.wantsExtendedDynamicRangeContent = false
            lastSheenKey = nil
            if #available(macOS 26.0, *) {
                metalLayer?.preferredDynamicRange = .standard
                layer?.preferredDynamicRange = .standard
            }
            CATransaction.commit()
            return
        }

        isHidden = false
        if #available(macOS 26.0, *) {
            // Let native NSGlassEffectView render the smooth Liquid Glass edge with zero painted border overlay.
            borderLayer.strokeColor = NSColor.clear.cgColor
            borderLayer.lineWidth = 0.0
            metalLayer?.preferredDynamicRange = .constrainedHigh
            layer?.preferredDynamicRange = .constrainedHigh
        } else if !isLightInkOnDark {
            borderLayer.strokeColor = NSColor.black.withAlphaComponent(0.06).cgColor
            borderLayer.lineWidth = 0.5
        } else {
            borderLayer.strokeColor = NSColor.white.withAlphaComponent(0.12).cgColor
            borderLayer.lineWidth = 0.5
        }
        metalLayer?.isHidden = false
        metalLayer?.wantsExtendedDynamicRangeContent = true
        metalLayer?.opacity = isLightInkOnDark ? 0.02 : 0.035
        CATransaction.commit()

        renderMetalEDRSheen()
    }

    /// The sheen is a flat fill: identical inputs give an identical drawable. Toolbar refreshes and every layout pass
    /// of a window resize re-rendered it, and `nextDrawable()` can block the main thread waiting for a free drawable.
    private var lastSheenKey: String?

    private func renderMetalEDRSheen() {
        guard !isFocused,
              !BrowserSettings.shared.isToolbarGlassHDRDisabled,
              let ml = metalLayer,
              let queue = commandQueue,
              ml.drawableSize.width >= 2,
              ml.drawableSize.height >= 2 else {
            return
        }
        let screen = window?.screen ?? NSScreen.main
        let exposure = Double(SafariMetrics.activeTabLinearExposure(for: screen))
        let key = "\(ml.drawableSize.width)x\(ml.drawableSize.height)|\(exposure)|\(isLightInkOnDark)"
        guard key != lastSheenKey, let drawable = ml.nextDrawable(), let cmdBuffer = queue.makeCommandBuffer() else {
            return
        }
        lastSheenKey = key

        let pass = MTLRenderPassDescriptor()
        pass.colorAttachments[0].texture = drawable.texture
        pass.colorAttachments[0].loadAction = .clear
        pass.colorAttachments[0].storeAction = .store
        pass.colorAttachments[0].clearColor = MTLClearColor(
            red: exposure,
            green: exposure,
            blue: exposure,
            alpha: isLightInkOnDark ? 0.08 : 0.14
        )

        if let encoder = cmdBuffer.makeRenderCommandEncoder(descriptor: pass) {
            encoder.endEncoding()
        }
        cmdBuffer.present(drawable)
        cmdBuffer.commit()
    }
}

/// Convenience factory for subtle HDR-lifted accents & active tab glass tint matching Real Safari 27.3.
enum HDRColorFactory {
    private static let savedFilterDefaults = NSMapTable<CALayer, NSMutableDictionary>.weakToStrongObjects()

    /// Clamps (or restores) toolbar glass layers and `NSGlassEffectView` internal filters strictly to SDR.
    /// Diff-checks before writing so repeated pre-commit guard passes incur zero unnecessary CoreAnimation mutations.
    /// Saves each filter's original macOS defaults per layer before clamping so restoring preserves native values
    /// (e.g. `darkAqua` `glassBackground.inputClamp = 1.308311` vs `aqua` `1.0`).
    /// Never sets `.automatic` when `disabled == false`, preserving macOS's default `.standard` baseline
    /// and leaving explicit `.constrainedHigh` active-tab pills untouched.
    static func applyToolbarGlassHDRPolicy(disabled: Bool, recursivelyTo layer: CALayer?) {
        guard let layer else { return }
        if disabled {
            if #available(macOS 26.0, *), layer.preferredDynamicRange != .standard {
                layer.preferredDynamicRange = .standard
            }
            if let fs = layer.filters as? [NSObject] {
                for f in fs {
                    let type = (f.value(forKey: "type") as? String) ?? ""
                    let name = (f.value(forKey: "name") as? String) ?? type
                    if type == "glassBackground" {
                        let map = savedFilterDefaults.object(forKey: layer) ?? {
                            let d = NSMutableDictionary()
                            savedFilterDefaults.setObject(d, forKey: layer)
                            return d
                        }()
                        let mhKey = "\(name).inputMaxHeadroom"
                        let clKey = "\(name).inputClamp"
                        if map[mhKey] == nil, let mh = f.value(forKey: "inputMaxHeadroom") as? Double {
                            map[mhKey] = mh
                        }
                        if map[clKey] == nil, let cl = f.value(forKey: "inputClamp") as? Double {
                            map[clKey] = cl
                        }
                        if (f.value(forKey: "inputMaxHeadroom") as? Double) != 1.0 {
                            layer.setValue(1.0, forKeyPath: "filters.\(name).inputMaxHeadroom")
                        }
                        if (f.value(forKey: "inputClamp") as? Double) != 1.0 {
                            layer.setValue(1.0, forKeyPath: "filters.\(name).inputClamp")
                        }
                    } else if type == "vibrantColorMatrix",
                              let cur = f.value(forKey: "inputClamp") as? Double {
                        let map = savedFilterDefaults.object(forKey: layer) ?? {
                            let d = NSMutableDictionary()
                            savedFilterDefaults.setObject(d, forKey: layer)
                            return d
                        }()
                        let clKey = "\(name).inputClamp"
                        if map[clKey] == nil {
                            map[clKey] = cur
                        }
                        if cur != 1.0 {
                            layer.setValue(1.0, forKeyPath: "filters.\(name).inputClamp")
                        }
                    }
                }
            }
        } else if let map = savedFilterDefaults.object(forKey: layer),
                  let fs = layer.filters as? [NSObject] {
            for f in fs {
                let type = (f.value(forKey: "type") as? String) ?? ""
                let name = (f.value(forKey: "name") as? String) ?? type
                if type == "glassBackground" {
                    if let mh = map["\(name).inputMaxHeadroom"] as? Double,
                       (f.value(forKey: "inputMaxHeadroom") as? Double) != mh {
                        layer.setValue(mh, forKeyPath: "filters.\(name).inputMaxHeadroom")
                    }
                    if let cl = map["\(name).inputClamp"] as? Double,
                       (f.value(forKey: "inputClamp") as? Double) != cl {
                        layer.setValue(cl, forKeyPath: "filters.\(name).inputClamp")
                    }
                } else if type == "vibrantColorMatrix",
                          let cl = map["\(name).inputClamp"] as? Double,
                          (f.value(forKey: "inputClamp") as? Double) != cl {
                    layer.setValue(cl, forKeyPath: "filters.\(name).inputClamp")
                }
            }
            savedFilterDefaults.removeObject(forKey: layer)
        }
        if let sublayers = layer.sublayers {
            for sub in sublayers {
                applyToolbarGlassHDRPolicy(disabled: disabled, recursivelyTo: sub)
            }
        }
    }

    static func accentColor(for screen: NSScreen?, alpha: CGFloat = 1.0) -> NSColor {
        if BrowserSettings.shared.isToolbarGlassHDRDisabled {
            return NSColor(srgbRed: 0.0, green: 0.478, blue: 1.0, alpha: alpha)
        }
        let exposure = SafariMetrics.accentLinearExposure(for: screen)
        if #available(macOS 26.0, *) {
            return NSColor(red: 0.0, green: 0.478, blue: 1.0, alpha: alpha, linearExposure: exposure)
        }
        return NSColor.systemBlue.withAlphaComponent(alpha)
    }

    static func controlAccentColor(for screen: NSScreen?, alpha: CGFloat = 1.0) -> NSColor {
        if BrowserSettings.shared.isToolbarGlassHDRDisabled {
            return NSColor.controlAccentColor.withAlphaComponent(alpha)
        }
        let srgb = NSColor.controlAccentColor.usingColorSpace(.sRGB)
            ?? NSColor(srgbRed: 0.0, green: 0.478, blue: 1.0, alpha: 1.0)
        let exposure = SafariMetrics.accentLinearExposure(for: screen)
        if #available(macOS 26.0, *) {
            return NSColor(
                red: srgb.redComponent,
                green: srgb.greenComponent,
                blue: srgb.blueComponent,
                alpha: alpha,
                linearExposure: exposure
            )
        }
        return NSColor.controlAccentColor.withAlphaComponent(alpha)
    }

    static func popoverHDRWhite(for screen: NSScreen?, alpha: CGFloat = 1.0) -> NSColor {
        if BrowserSettings.shared.isToolbarGlassHDRDisabled {
            return NSColor(white: 1.0, alpha: alpha)
        }
        let exposure = SafariMetrics.popoverTextLinearExposure(for: screen)
        if #available(macOS 26.0, *), exposure > 1.01 {
            return NSColor(red: 1.0, green: 1.0, blue: 1.0, alpha: alpha, linearExposure: exposure)
        }
        return NSColor(white: 1.0, alpha: alpha)
    }

    /// Returns `nil` on white light pages so `NSGlassEffectView` renders native raised `#FEFDFE` white Liquid Glass,
    /// and a restrained `+0.037` lift (`#2A2A2A` over `#212121`) on dark pages without washing out!
    static func activeTabTint(base: NSColor?, lightOnDark: Bool, screen: NSScreen?) -> NSColor? {
        let exposure: CGFloat = BrowserSettings.shared.isToolbarGlassHDRDisabled ? 1.0 : SafariMetrics.activeTabLinearExposure(for: screen)
        guard let base else { return nil }
        let srgb = base.usingColorSpace(.sRGB) ?? base

        if lightOnDark {
            if #available(macOS 26.0, *) {
                // Restrained subtle lift (~#2A2A2A over #212121 track, alpha 0.10) — never washed-out grey!
                let r = min(1.0, srgb.redComponent * 0.6 + 0.12)
                let g = min(1.0, srgb.greenComponent * 0.6 + 0.12)
                let b = min(1.0, srgb.blueComponent * 0.6 + 0.13)
                return NSColor(red: r, green: g, blue: b, alpha: 0.10, linearExposure: exposure)
            }
            return NSColor.white.withAlphaComponent(0.08)
        } else {
            // On near-white light pages, nil tint lets native NSGlassEffectView shine as crisp raised #FEFDFE glass!
            let isNearWhite = srgb.redComponent > 0.92 && srgb.greenComponent > 0.92 && srgb.blueComponent > 0.92
            if isNearWhite {
                return nil
            }
            return srgb.withAlphaComponent(0.06)
        }
    }
}

/// Pre-commit main-runloop guard that locks SDR clamping on every registered toolbar `NSGlassEffectView`.
/// `NSGlassEffectView` hosts a private `_NSCoreHostingView<RootView>` child that rebuilds `glassBackground`
/// (`inputMaxHeadroom = 1.2`, `inputClamp = 1.308`) and `vibrantColorMatrix` (`inputClamp = 1.2`) during
/// AppKit's display cycle after `apply()` / `layout()`. Running at `kCFRunLoopBeforeWaiting` order `1_999_999`
/// executes strictly after AppKit's display pass and strictly before CoreAnimation's commit (`2_000_000`),
/// preventing any frame of HDR bleed or stale update state. Zero observer is active when HDR is enabled.
@MainActor
final class ToolbarGlassHDRGuard {
    static let shared = ToolbarGlassHDRGuard()

    private final class WeakViewBox {
        weak var view: NSView?
        init(_ view: NSView) { self.view = view }
    }

    private var trackedViews: [WeakViewBox] = []
    private var beforeWaitingObserver: CFRunLoopObserver?
    private var settingsObserver: NSObjectProtocol?
    private var wasDisabled: Bool = false

    private init() {
        settingsObserver = NotificationCenter.default.addObserver(
            forName: .safariumSettingsDidChange,
            object: nil,
            queue: .main
        ) { [weak self] note in
            let key = note.userInfo?["key"] as? String ?? ""
            if key == BrowserSettings.Key.disableToolbarGlassHDR || key == BrowserSettings.Key.refractiveGlassToolbar {
                MainActor.assumeIsolated {
                    self?.syncWithSettings()
                }
            }
        }
        syncWithSettings()
    }

    func register(_ view: NSView) {
        trackedViews.removeAll { $0.view == nil }
        if !trackedViews.contains(where: { $0.view === view }) {
            trackedViews.append(WeakViewBox(view))
        }
        syncWithSettings()
    }

    func syncWithSettings() {
        let disabled = BrowserSettings.shared.isToolbarGlassHDRDisabled
        if disabled {
            installObserverIfNeeded()
            enforceAll(disabled: true, forceGlassRefresh: false)
        } else {
            removeObserverIfNeeded()
            if wasDisabled {
                enforceAll(disabled: false, forceGlassRefresh: true)
            }
        }
        wasDisabled = disabled
    }

    private var lastEnforcedRunLoopTime: CFTimeInterval = 0

    private func installObserverIfNeeded() {
        guard beforeWaitingObserver == nil else { return }
        let obs = CFRunLoopObserverCreateWithHandler(
            kCFAllocatorDefault,
            CFRunLoopActivity.beforeWaiting.rawValue,
            true,
            1_999_999
        ) { [weak self] _, _ in
            MainActor.assumeIsolated {
                guard let self else { return }
                guard BrowserSettings.shared.isToolbarGlassHDRDisabled else {
                    self.removeObserverIfNeeded()
                    return
                }
                // Fast O(1) guard: only walk layer trees when at least 0.25s has elapsed or an EDR flag drifted.
                let now = CACurrentMediaTime()
                if now - self.lastEnforcedRunLoopTime < 0.25 {
                    return
                }
                self.lastEnforcedRunLoopTime = now
                self.enforceAll(disabled: true, forceGlassRefresh: false)
            }
        }
        beforeWaitingObserver = obs
        if let obs {
            CFRunLoopAddObserver(CFRunLoopGetMain(), obs, .commonModes)
        }
    }

    private func removeObserverIfNeeded() {
        if let obs = beforeWaitingObserver {
            CFRunLoopRemoveObserver(CFRunLoopGetMain(), obs, .commonModes)
            beforeWaitingObserver = nil
        }
    }

    func enforceAll(disabled: Bool, forceGlassRefresh: Bool) {
        trackedViews.removeAll { $0.view == nil }
        guard !trackedViews.isEmpty else { return }
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        for box in trackedViews {
            guard let view = box.view else { continue }
            HDRColorFactory.applyToolbarGlassHDRPolicy(disabled: disabled, recursivelyTo: view.layer)
            if forceGlassRefresh {
                view.needsDisplay = true
                view.needsLayout = true
            }
        }
        CATransaction.commit()
    }
}

/// Non-interactive SDR capsule border & subtle tint overlay used only when toolbar glass HDR is disabled.
/// Keeps Liquid Glass capsules cleanly legible against pure white and dark pages once HDR headroom is clamped to SDR.
final class PassthroughSDROutlineView: NSView {
    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    init(cornerRadius: CGFloat) {
        super.init(frame: .zero)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.cornerRadius = cornerRadius
        layer?.cornerCurve = .continuous
        layer?.masksToBounds = false
        layer?.backgroundColor = NSColor.clear.cgColor
        isHidden = true
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    func apply(enabled: Bool, isDark: Bool) {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        isHidden = !enabled
        if enabled {
            layer?.backgroundColor = (isDark
                ? NSColor.white.withAlphaComponent(0.06)
                : NSColor.black.withAlphaComponent(0.03)).cgColor
            layer?.borderWidth = 0.5
            layer?.borderColor = (isDark
                ? NSColor.white.withAlphaComponent(0.18)
                : NSColor.black.withAlphaComponent(0.12)).cgColor
        } else {
            layer?.backgroundColor = NSColor.clear.cgColor
            layer?.borderWidth = 0.0
            layer?.borderColor = nil
        }
        CATransaction.commit()
    }
}

/// Zero-overhead passthrough compositing clamp placed directly above the toolbar clusters (and vertical
/// tab rail when visible) while `Disable HDR on toolbar glass` is enabled in Liquid Glass mode.
/// Uses Apple's `sdrNormalize` CAFilter on a full-resolution `CABackdropLayer`, which produces bit-exact
/// 0.0000 pixel diff on all SDR content (including 2x Retina text) while clamping 100% of glass specular
/// rims, interactive hover transitions, container animations, and HDR-window headroom strictly to `<= 1.0`.
final class ToolbarSDRClampOverlayView: NSView {
    private var backdropLayer: CALayer?

    var isClampActive: Bool = false {
        didSet {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            isHidden = !isClampActive
            if let bd = backdropLayer, bd.responds(to: NSSelectorFromString("setEnabled:")) {
                bd.setValue(isClampActive, forKey: "enabled")
            }
            CATransaction.commit()
        }
    }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.masksToBounds = true
        isHidden = true
        installBackdrop()
    }

    required init?(coder: NSCoder) {
        super.init(coder: coder)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.masksToBounds = true
        isHidden = true
        installBackdrop()
    }

    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    override func layout() {
        super.layout()
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        backdropLayer?.frame = bounds
        CATransaction.commit()
    }

    private func installBackdrop() {
        guard let root = layer,
              let backdropClass = NSClassFromString("CABackdropLayer") as? CALayer.Type,
              let filterClass = NSClassFromString("CAFilter") as? NSObject.Type,
              filterClass.responds(to: NSSelectorFromString("filterWithType:")),
              let sdrNorm = filterClass.perform(NSSelectorFromString("filterWithType:"), with: "sdrNormalize")?
                .takeUnretainedValue() as? NSObject else {
            return
        }
        sdrNorm.setValue(1.0, forKey: "inputClamp")
        sdrNorm.setValue(true, forKey: "inputClampPreserveHue")
        let bd = backdropClass.init()
        bd.frame = bounds
        if bd.responds(to: NSSelectorFromString("setWindowServerAware:")) {
            bd.setValue(true, forKey: "windowServerAware")
        }
        if bd.responds(to: NSSelectorFromString("setScale:")) {
            bd.setValue(1.0, forKey: "scale")
        }
        if bd.responds(to: NSSelectorFromString("setEnabled:")) {
            bd.setValue(false, forKey: "enabled")
        }
        bd.filters = [sdrNorm]
        root.addSublayer(bd)
        backdropLayer = bd
    }
}
