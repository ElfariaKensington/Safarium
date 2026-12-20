import AppKit

/// Unified Liquid Glass toolbar capsule (`NSGlassEffectView` with `effectIsInteractive = true`,
/// `height = 38 pt`, `cornerRadius = 19 pt`) matching macOS 27.3 Safari's exact concentric geometry
/// (`19 pt` radius + `7 pt` top inset = `26 pt` concentric with window corner):
/// - Left Group 1: `[sidebar.left  chevron.down]` (`64 × 38 pt`)
/// - Left Group 2: `[chevron.backward]` (`38 × 38 pt`) or `[chevron.backward  chevron.forward]` (`75 × 38 pt`)
/// - Right Group: `[arrow.down.circle  square.and.arrow.up  plus  square.on.square]` (`155 × 38 pt`)
/// - Sidebar Header: `[plus.square.on.square  sidebar.left]` (`76 × 38 pt`)
/// Immutable light/dark `NSGlassEffectView` pair.
/// Never mutates `NSGlassEffectView.appearance` after init: on macOS 26/27 appearance mutations
/// force `NSGlassEffectView`'s internal SwiftUI `ViewGraph` / `SDFLayer` to rebuild on the main thread
/// (~4–5 ms per glass view) and cause content inside `contentView` to fade through vibrancy filters for ~0.45 s.
/// Swapping light <-> dark is pure GPU opacity crossfade (0 ms layout/SwiftUI cost).
/// On macOS 26+, `tintColor` is applied directly to the active `NSGlassEffectView` (only when changed)
/// so the tint modulates inside `CABackdropLayer` underneath the native specular rim and preserves HDR shine.
/// The flat `tintOverlay` is retained solely for the macOS < 26 `NSVisualEffectView` fallback.
final class AdaptiveGlassSurfaceView: NSView {
    private let lightGlass: NSView
    private let darkGlass: NSView?
    private let tintOverlay = NSView()
    private var currentCornerRadius: CGFloat
    private var currentInteractive: Bool
    private weak var interactionTargetView: NSView?
    private var currentPrefersLightInk: Bool?
    private var currentTintCGColor: CGColor?
    private var currentLightTintCGColor: CGColor?
    private var currentDarkTintCGColor: CGColor?
    private var currentHDRDisabled: Bool?

    override func hitTest(_ point: NSPoint) -> NSView? { nil }

    init(cornerRadius: CGFloat, interactive: Bool = false) {
        self.currentCornerRadius = cornerRadius
        self.currentInteractive = interactive

        if #available(macOS 26.0, *) {
            func makeGlass(appearance: NSAppearance.Name) -> NSGlassEffectView {
                let gv = NSGlassEffectView()
                gv.style = .regular
                gv.cornerRadius = cornerRadius
                gv.appearance = NSAppearance(named: appearance)
                gv.tintColor = nil
                #if compiler(>=6.4)
                if #available(macOS 27.0, *) {
                    gv.effectIsInteractive = interactive
                }
                #endif
                gv.translatesAutoresizingMaskIntoConstraints = false
                gv.wantsLayer = true
                ToolbarGlassHDRGuard.shared.register(gv)
                return gv
            }
            let light = makeGlass(appearance: .aqua)
            let dark = makeGlass(appearance: .darkAqua)
            light.layer?.opacity = 1.0
            dark.layer?.opacity = 0.0
            self.lightGlass = light
            self.darkGlass = dark
        } else {
            let vev = NSVisualEffectView()
            vev.material = .hudWindow
            vev.blendingMode = .withinWindow
            vev.state = .active
            vev.translatesAutoresizingMaskIntoConstraints = false
            vev.wantsLayer = true
            vev.layer?.cornerRadius = cornerRadius
            vev.layer?.cornerCurve = .continuous
            vev.layer?.masksToBounds = true
            self.lightGlass = vev
            self.darkGlass = nil
        }

        super.init(frame: .zero)
        translatesAutoresizingMaskIntoConstraints = false
        wantsLayer = true
        layer?.masksToBounds = false

        addSubview(lightGlass)
        NSLayoutConstraint.activate([
            lightGlass.leadingAnchor.constraint(equalTo: leadingAnchor),
            lightGlass.trailingAnchor.constraint(equalTo: trailingAnchor),
            lightGlass.topAnchor.constraint(equalTo: topAnchor),
            lightGlass.bottomAnchor.constraint(equalTo: bottomAnchor)
        ])
        if let darkGlass {
            addSubview(darkGlass)
            NSLayoutConstraint.activate([
                darkGlass.leadingAnchor.constraint(equalTo: leadingAnchor),
                darkGlass.trailingAnchor.constraint(equalTo: trailingAnchor),
                darkGlass.topAnchor.constraint(equalTo: topAnchor),
                darkGlass.bottomAnchor.constraint(equalTo: bottomAnchor)
            ])
        }

        tintOverlay.translatesAutoresizingMaskIntoConstraints = false
        tintOverlay.wantsLayer = true
        tintOverlay.layer?.cornerRadius = cornerRadius
        tintOverlay.layer?.cornerCurve = .continuous
        tintOverlay.layer?.masksToBounds = true
        tintOverlay.layer?.backgroundColor = NSColor.clear.cgColor
        tintOverlay.isHidden = (darkGlass != nil)
        addSubview(tintOverlay)
        NSLayoutConstraint.activate([
            tintOverlay.leadingAnchor.constraint(equalTo: leadingAnchor),
            tintOverlay.trailingAnchor.constraint(equalTo: trailingAnchor),
            tintOverlay.topAnchor.constraint(equalTo: topAnchor),
            tintOverlay.bottomAnchor.constraint(equalTo: bottomAnchor)
        ])
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    var cornerRadius: CGFloat {
        get { currentCornerRadius }
        set {
            guard abs(currentCornerRadius - newValue) > 0.01 else { return }
            currentCornerRadius = newValue
            if #available(macOS 26.0, *) {
                if let lg = lightGlass as? NSGlassEffectView { lg.cornerRadius = newValue }
                if let dg = darkGlass as? NSGlassEffectView { dg.cornerRadius = newValue }
            } else {
                lightGlass.layer?.cornerRadius = newValue
            }
            tintOverlay.layer?.cornerRadius = newValue
        }
    }

    var effectIsInteractive: Bool {
        get { currentInteractive }
        set {
            guard currentInteractive != newValue else { return }
            currentInteractive = newValue
            #if compiler(>=6.4)
            if #available(macOS 27.0, *) {
                if let lg = lightGlass as? NSGlassEffectView { lg.effectIsInteractive = newValue }
                if let dg = darkGlass as? NSGlassEffectView { dg.effectIsInteractive = newValue }
                if let target = interactionTargetView {
                    attachInteractionTarget(target)
                }
            }
            #endif
        }
    }

    /// Routes macOS 27's native `AppKit.FlexiGlass` touchdown + drag recognizer onto `target`
    /// so toolbar controls placed outside `NSGlassEffectView.contentView` still trigger the
    /// full Liquid Glass specular HDR shine and elastic stretch on press and drag.
    func setInteractionTargetView(_ target: NSView?) {
        interactionTargetView = target
        attachInteractionTarget(target)
    }

    private func attachInteractionTarget(_ target: NSView?) {
        #if compiler(>=6.4)
        if #available(macOS 27.0, *) {
            let sel = NSSelectorFromString("set_flexInteractionGestureTargetView:")
            if let lg = lightGlass as? NSGlassEffectView, lg.responds(to: sel) {
                lg.perform(sel, with: target)
            }
            if let dg = darkGlass as? NSGlassEffectView, dg.responds(to: sel) {
                dg.perform(sel, with: target)
            }
        }
        #endif
    }

    @available(macOS 26.0, *)
    func setDynamicRange(_ range: CALayer.DynamicRange) {
        if layer?.preferredDynamicRange != range { layer?.preferredDynamicRange = range }
        if lightGlass.layer?.preferredDynamicRange != range { lightGlass.layer?.preferredDynamicRange = range }
        if darkGlass?.layer?.preferredDynamicRange != range { darkGlass?.layer?.preferredDynamicRange = range }
        if tintOverlay.layer?.preferredDynamicRange != range { tintOverlay.layer?.preferredDynamicRange = range }
    }

    func removeAllAnimations() {
        layer?.removeAllAnimations()
        lightGlass.layer?.removeAllAnimations()
        darkGlass?.layer?.removeAllAnimations()
        tintOverlay.layer?.removeAllAnimations()
    }

    func apply(
        prefersLightInk: Bool,
        tintColor: NSColor?,
        hdrDisabled: Bool,
        animated: Bool,
        duration: TimeInterval = SafariMetrics.topEdgeTintAnimationDuration
    ) {
        let inkChanged = (currentPrefersLightInk != prefersLightInk)
        currentPrefersLightInk = prefersLightInk

        // View-backed layers often suppress implicit actions during input.
        // Animate material properties only when their target actually changes.
        func transition(_ layer: CALayer?, _ key: String, to value: Any) {
            guard let layer else { return }
            let name = "chrome." + key
            let previous = (layer.presentation() ?? layer).value(forKey: key)
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            layer.setValue(value, forKey: key)
            if animated, duration > 0, window?.isVisible == true, !MotionPreference.reduced, let previous {
                let fade = CABasicAnimation(keyPath: key)
                fade.fromValue = previous
                fade.toValue = value
                fade.duration = duration
                fade.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                layer.add(fade, forKey: name)
            } else {
                layer.removeAnimation(forKey: name)
            }
            CATransaction.commit()
        }
        if #available(macOS 26.0, *), darkGlass != nil {
            let targetCG = tintColor?.cgColor
            if prefersLightInk {
                if currentDarkTintCGColor != targetCG {
                    currentDarkTintCGColor = targetCG
                    if let dg = darkGlass as? NSGlassEffectView {
                        dg.tintColor = tintColor
                    }
                }
            } else {
                if currentLightTintCGColor != targetCG {
                    currentLightTintCGColor = targetCG
                    if let lg = lightGlass as? NSGlassEffectView {
                        lg.tintColor = tintColor
                    }
                }
            }
        } else {
            let targetCG = (tintColor ?? NSColor.clear).cgColor
            if currentTintCGColor != targetCG {
                currentTintCGColor = targetCG
                transition(tintOverlay.layer, "backgroundColor", to: targetCG)
            }
        }

        if inkChanged {
            if let darkGlass {
                transition(lightGlass.layer, "opacity", to: prefersLightInk ? 0.0 : 1.0)
                transition(darkGlass.layer, "opacity", to: prefersLightInk ? 1.0 : 0.0)
            } else {
                let target = NSAppearance(named: prefersLightInk ? .darkAqua : .aqua)
                if lightGlass.appearance?.name != target?.name {
                    lightGlass.appearance = target
                }
            }
        }

        if hdrDisabled || (currentHDRDisabled == true && !hdrDisabled) {
            currentHDRDisabled = hdrDisabled
            HDRColorFactory.applyToolbarGlassHDRPolicy(disabled: hdrDisabled, recursivelyTo: lightGlass.layer)
            if let darkGlass {
                HDRColorFactory.applyToolbarGlassHDRPolicy(disabled: hdrDisabled, recursivelyTo: darkGlass.layer)
            }
        } else if currentHDRDisabled == nil {
            currentHDRDisabled = hdrDisabled
        }
    }
}

final class GlassActionCapsule: NSView {
    struct ActionSpec {
        let id: String
        let symbolName: String
        let title: String?
        let tooltip: String
        let width: CGFloat
        let pointSize: CGFloat
        let weight: NSFont.Weight
        let imageOffsetX: CGFloat
        let fullContrastInk: Bool
        let hoverPillSize: NSSize?
        let hoverPillOffsetX: CGFloat
        let onClick: () -> Void
        let longPressMenuProvider: (() -> NSMenu?)?

        init(
            id: String,
            symbolName: String = "",
            title: String? = nil,
            tooltip: String,
            width: CGFloat,
            pointSize: CGFloat = 16.5,
            weight: NSFont.Weight = .regular,
            imageOffsetX: CGFloat = 0.0,
            fullContrastInk: Bool = false,
            hoverPillSize: NSSize? = nil,
            hoverPillOffsetX: CGFloat = 0.0,
            onClick: @escaping () -> Void,
            longPressMenuProvider: (() -> NSMenu?)? = nil
        ) {
            self.id = id
            self.symbolName = symbolName
            self.title = title
            self.tooltip = tooltip
            self.width = width
            self.pointSize = pointSize
            self.weight = weight
            self.imageOffsetX = imageOffsetX
            self.fullContrastInk = fullContrastInk
            self.hoverPillSize = hoverPillSize
            self.hoverPillOffsetX = hoverPillOffsetX
            self.onClick = onClick
            self.longPressMenuProvider = longPressMenuProvider
        }
    }

    private let glassView: NSView
    private let sdrOutlineView = PassthroughSDROutlineView(cornerRadius: SafariMetrics.glassButtonCornerRadius)
    private let stackView = NSStackView()
    private var buttons: [String: NSButton] = [:]
    private var suppressedTooltips: [String: String]?
    private var actions: [String: () -> Void] = [:]
    private var buttonWidthConstraints: [String: NSLayoutConstraint] = [:]
    private var enabledState: [String: Bool] = [:]
    private var activeState: [String: Bool] = [:]
    private var tintColorOverrides: [String: NSColor] = [:]
    private var totalWidthConstraint: NSLayoutConstraint?
    private var specs: [ActionSpec] = []
    private var hiddenIDs: Set<String> = []
    private var theme: AdaptiveChromeTheme = .defaultLight
    private var lastAppliedButtonInk: Bool?
    private var lastAppliedGlassTintCG: CGColor?
    private var lastAppliedGlassHDRDisabled: Bool?
    private let forceSystemLightAppearance: Bool
    private let fullSlotHover: Bool
    private let showsSegmentDivider: Bool
    private var segmentDividerView: NSView?

    // Merged extension icon slots + clean invisible drag placeholder (zero ring/circle)
    private var mergedButtons: [String: ExtensionToolbarIconButton] = [:]
    private var mergedButtonConstraints: [String: [NSLayoutConstraint]] = [:]
    private var placeholderView: NSView?
    private var placeholderWidthConstraint: NSLayoutConstraint?

    private let horizontalPadding: CGFloat

    var extensionSlotWidth: CGFloat {
        horizontalPadding == 0 ? 34.0 : 32.0
    }

    var hasMergedExtensions: Bool {
        !mergedButtons.isEmpty
    }

    var hasPlaceholder: Bool {
        placeholderView?.superview != nil
    }

    var currentRequiredWidth: CGFloat {
        requiredWidth(hiddenOverrides: [:])
    }

    func requiredWidth(hiddenOverrides: [String: Bool]) -> CGFloat {
        let visibleNativeW = specs.reduce(CGFloat(0.0)) { acc, item in
            let isHidden = hiddenOverrides[item.id] ?? hiddenIDs.contains(item.id)
            return isHidden ? acc : (acc + item.width)
        }
        let extW = CGFloat(mergedButtons.count) * extensionSlotWidth
        let phW: CGFloat = hasPlaceholder ? (placeholderWidthConstraint?.constant ?? extensionSlotWidth) : 0.0
        let contentW = visibleNativeW + extW + phW
        guard contentW > 0 else { return 0.0 }
        return max(SafariMetrics.glassButtonSize, contentW + horizontalPadding * 2.0)
    }

    init(
        specs: [ActionSpec],
        horizontalPadding: CGFloat = 3.0,
        forceSystemLightAppearance: Bool = false,
        fullSlotHover: Bool = false,
        showsSegmentDivider: Bool = false
    ) {
        self.specs = specs
        self.horizontalPadding = horizontalPadding
        self.forceSystemLightAppearance = forceSystemLightAppearance
        self.fullSlotHover = fullSlotHover
        self.showsSegmentDivider = showsSegmentDivider

        if #available(macOS 26.0, *) {
            let gv = NSGlassEffectView()
            gv.style = .regular
            gv.cornerRadius = SafariMetrics.glassButtonCornerRadius
            #if compiler(>=6.4)
            if #available(macOS 27.0, *) {
                gv.effectIsInteractive = true
            }
            #endif
            self.glassView = gv
            ToolbarGlassHDRGuard.shared.register(gv)
        } else {
            let vev = NSVisualEffectView()
            vev.material = .hudWindow
            vev.blendingMode = .withinWindow
            vev.wantsLayer = true
            vev.layer?.cornerRadius = SafariMetrics.glassButtonCornerRadius
            self.glassView = vev
        }

        let initialWidth = specs.reduce(horizontalPadding * 2) { $0 + $1.width }
        super.init(frame: NSRect(x: 0, y: 0, width: initialWidth, height: SafariMetrics.glassButtonSize))
        setupHierarchy(initialWidth: initialWidth)
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    private func setupHierarchy(initialWidth: CGFloat) {
        translatesAutoresizingMaskIntoConstraints = false
        setContentHuggingPriority(.required, for: .horizontal)
        setContentCompressionResistancePriority(.defaultLow, for: .horizontal)

        let wc = widthAnchor.constraint(equalToConstant: initialWidth)
        // Below `required` so a collapsed (width 0) parent cluster wins quietly instead of AppKit logging an unsatisfiable-constraint break.
        wc.priority = .init(999)
        self.totalWidthConstraint = wc
        NSLayoutConstraint.activate([
            wc,
            heightAnchor.constraint(equalToConstant: SafariMetrics.glassButtonSize)
        ])

        glassView.translatesAutoresizingMaskIntoConstraints = false
        addSubview(glassView)
        NSLayoutConstraint.activate([
            glassView.leadingAnchor.constraint(equalTo: leadingAnchor),
            glassView.trailingAnchor.constraint(equalTo: trailingAnchor),
            glassView.topAnchor.constraint(equalTo: topAnchor),
            glassView.bottomAnchor.constraint(equalTo: bottomAnchor)
        ])

        addSubview(sdrOutlineView)
        NSLayoutConstraint.activate([
            sdrOutlineView.leadingAnchor.constraint(equalTo: leadingAnchor),
            sdrOutlineView.trailingAnchor.constraint(equalTo: trailingAnchor),
            sdrOutlineView.topAnchor.constraint(equalTo: topAnchor),
            sdrOutlineView.bottomAnchor.constraint(equalTo: bottomAnchor)
        ])

        stackView.orientation = .horizontal
        stackView.alignment = .centerY
        stackView.spacing = 0
        syncStackEdgeInsets()
        if fullSlotHover {
            stackView.wantsLayer = true
            stackView.layer?.masksToBounds = true
            stackView.layer?.cornerRadius = SafariMetrics.glassButtonCornerRadius
            stackView.layer?.cornerCurve = .continuous
        }

        for spec in specs {
            let btn = HoverableToolbarGlyphButton()
            btn.fullSlotHover = fullSlotHover
            btn.imageOffsetX = spec.imageOffsetX
            btn.hoverPillSize = spec.hoverPillSize
            btn.hoverPillOffsetX = spec.hoverPillOffsetX
            btn.translatesAutoresizingMaskIntoConstraints = false
            btn.isBordered = false
            btn.bezelStyle = .regularSquare
            if let title = spec.title {
                btn.title = title
                btn.imagePosition = .noImage
                btn.font = NSFont.systemFont(ofSize: spec.pointSize, weight: spec.weight)
            } else {
                btn.image = AssetLoader.shared.symbol(named: spec.symbolName, pointSize: spec.pointSize, weight: spec.weight)
                btn.imagePosition = .imageOnly
                btn.imageScaling = .scaleProportionallyDown
            }
            btn.toolTip = spec.tooltip
            btn.identifier = NSUserInterfaceItemIdentifier(spec.id)
            btn.target = self
            btn.action = #selector(handleButtonClick(_:))
            btn.longPressMenuProvider = spec.longPressMenuProvider

            let bwc = btn.widthAnchor.constraint(equalToConstant: spec.width)
            let buttonHeight: CGFloat = (fullSlotHover || spec.hoverPillSize != nil) ? SafariMetrics.glassButtonSize : (SafariMetrics.glassButtonSize - 4)
            NSLayoutConstraint.activate([
                bwc,
                btn.heightAnchor.constraint(equalToConstant: buttonHeight)
            ])

            buttons[spec.id] = btn
            actions[spec.id] = spec.onClick
            buttonWidthConstraints[spec.id] = bwc
            enabledState[spec.id] = true
            activeState[spec.id] = false
            stackView.addArrangedSubview(btn)
        }
        updateFullSlotHoverCorners()

        // Host the button stack directly inside NSGlassEffectView.contentView so macOS 27 composites
        // hover circles behind the native FlexiGlass HDR touchdown + drag shine — matching Safari.
        if #available(macOS 26.0, *), let gv = glassView as? NSGlassEffectView {
            stackView.translatesAutoresizingMaskIntoConstraints = true
            stackView.autoresizingMask = [.width, .height]
            gv.contentView = stackView
        } else {
            stackView.translatesAutoresizingMaskIntoConstraints = false
            glassView.addSubview(stackView)
            NSLayoutConstraint.activate([
                stackView.leadingAnchor.constraint(equalTo: glassView.leadingAnchor),
                stackView.trailingAnchor.constraint(equalTo: glassView.trailingAnchor),
                stackView.topAnchor.constraint(equalTo: glassView.topAnchor),
                stackView.bottomAnchor.constraint(equalTo: glassView.bottomAnchor)
            ])
        }

        updateAppearance(animated: false, forceButtons: true)
    }

    func button(for id: String) -> NSButton? {
        buttons[id]
    }

    func setTooltip(_ tooltip: String, for id: String) {
        guard let button = buttons[id] else { return }
        if suppressedTooltips != nil {
            suppressedTooltips?[id] = tooltip
        } else {
            button.toolTip = tooltip
        }
    }

    func setTooltipsSuppressed(_ suppressed: Bool) {
        if suppressed {
            guard suppressedTooltips == nil else { return }
            suppressedTooltips = buttons.compactMapValues(\.toolTip)
            for button in buttons.values {
                button.toolTip = nil
            }
        } else if let saved = suppressedTooltips {
            suppressedTooltips = nil
            for (id, tooltip) in saved where buttons[id]?.toolTip == nil {
                buttons[id]?.toolTip = tooltip
            }
        }
    }

    func presentMenu(_ menu: NSMenu, anchoredToButton id: String) {
        if let btn = buttons[id] as? HoverableToolbarGlyphButton {
            btn.presentAttachedMenu(menu)
        } else if let btn = buttons[id] {
            let popupY: CGFloat = btn.isFlipped ? (btn.bounds.height + 2.0) : -2.0
            menu.popUp(positioning: nil, at: NSPoint(x: 0, y: popupY), in: btn)
        }
    }

    func setEnabled(_ enabled: Bool, for id: String) {
        // Toolbar refreshes call this on every tab event; re-applying the glass appearance when nothing changed
        // makes NSGlassEffectView rebuild its vibrant filters, which reads as the whole capsule dimming for a moment.
        if enabledState[id] == enabled, buttons[id]?.isEnabled ?? enabled == enabled { return }
        enabledState[id] = enabled
        buttons[id]?.isEnabled = enabled
        updateAppearance()
    }

    func setActive(_ active: Bool, for id: String) {
        if activeState[id] == active { return }
        activeState[id] = active
        updateAppearance()
    }

    func setTintColorOverride(_ color: NSColor?, for id: String) {
        if let color {
            tintColorOverrides[id] = color
        } else {
            tintColorOverrides.removeValue(forKey: id)
        }
        updateAppearance()
    }

    private var buttonHideTokens: [String: Int] = [:]

    func setHidden(_ hidden: Bool, for id: String, animated: Bool = true, insideEnclosingAnimation: Bool = false) {
        let wasHidden = hiddenIDs.contains(id)
        guard wasHidden != hidden else { return }
        if hidden {
            hiddenIDs.insert(id)
        } else {
            hiddenIDs.remove(id)
        }

        guard let spec = specs.first(where: { $0.id == id }),
              let btn = buttons[id] else { return }

        let reqW = currentRequiredWidth
        let targetWidth = reqW > 0.5 ? max(SafariMetrics.glassButtonSize, reqW) : 0.0
        syncStackEdgeInsets()

        let nextToken = (buttonHideTokens[id] ?? 0) &+ 1
        buttonHideTokens[id] = nextToken

        let apply = {
            btn.isHidden = hidden
            self.buttonWidthConstraints[id]?.constant = hidden ? 0 : spec.width
            self.totalWidthConstraint?.constant = targetWidth
        }

        let useAnim = animated && !MotionPreference.reduced && window?.isVisible == true && bounds.width > 1.0
        if useAnim {
            if !insideEnclosingAnimation {
                layoutSubtreeIfNeeded()
            }
            btn.wantsLayer = true
            btn.layer?.removeAnimation(forKey: "navPopIn")
            btn.layer?.removeAnimation(forKey: "navPopOut")
            btn.layer?.removeAnimation(forKey: "navOpacityFade")
            if !hidden {
                btn.isHidden = false
                btn.alphaValue = 0.0
            }
            let morphDuration = SafariMetrics.tabSwitchTransitionDuration
            NSAnimationContext.runAnimationGroup({ ctx in
                ctx.duration = morphDuration
                ctx.timingFunction = SafariMetrics.tabReflowTimingFunction()
                ctx.allowsImplicitAnimation = true
                if !hidden {
                    btn.animator().alphaValue = 1.0
                }
                self.buttonWidthConstraints[id]?.animator().constant = hidden ? 0 : spec.width
                self.totalWidthConstraint?.animator().constant = targetWidth
                if !insideEnclosingAnimation {
                    self.layoutSubtreeIfNeeded()
                }
            }, completionHandler: { [weak self, weak btn] in
                guard let self, let btn, self.buttonHideTokens[id] == nextToken else { return }
                if self.hiddenIDs.contains(id) {
                    btn.isHidden = true
                    btn.alphaValue = 1.0
                    btn.layer?.opacity = 1.0
                    btn.layer?.removeAnimation(forKey: "navOpacityFade")
                }
                self.updateSegmentDivider(animated: false)
            })
            if let layer = btn.layer {
                let cx = max(16.0, btn.bounds.midX)
                let cy = max(16.0, btn.bounds.midY)
                var scaledT = CATransform3DIdentity
                scaledT = CATransform3DTranslate(scaledT, cx, cy, 0)
                // Critically damped gentle bloom/collapse (0.84 <-> 1.0, zero cartoon bounce)
                scaledT = CATransform3DScale(scaledT, 0.84, 0.84, 1.0)
                scaledT = CATransform3DTranslate(scaledT, -cx, -cy, 0)
                if !hidden {
                    let spring = CASpringAnimation(keyPath: "transform")
                    spring.preferFullRefreshRate()
                    spring.mass = 1.0
                    spring.stiffness = 620.0
                    spring.damping = 49.8
                    spring.initialVelocity = 0.0
                    spring.fromValue = NSValue(caTransform3D: scaledT)
                    spring.toValue = NSValue(caTransform3D: CATransform3DIdentity)
                    spring.duration = spring.settlingDuration
                    layer.add(spring, forKey: "navPopIn")
                } else {
                    // Dissolve quickly before the contracting capsule edge reaches the hiding glyph
                    let fadeOut = CABasicAnimation(keyPath: "opacity")
                    fadeOut.preferFullRefreshRate()
                    fadeOut.fromValue = layer.presentation()?.opacity ?? layer.opacity
                    fadeOut.toValue = 0.0
                    fadeOut.duration = 0.095
                    fadeOut.timingFunction = CAMediaTimingFunction(name: .easeOut)
                    fadeOut.fillMode = .forwards
                    fadeOut.isRemovedOnCompletion = false
                    layer.opacity = 0.0
                    layer.add(fadeOut, forKey: "navOpacityFade")

                    let shrink = CABasicAnimation(keyPath: "transform")
                    shrink.preferFullRefreshRate()
                    shrink.fromValue = NSValue(caTransform3D: CATransform3DIdentity)
                    shrink.toValue = NSValue(caTransform3D: scaledT)
                    shrink.duration = 0.11
                    shrink.timingFunction = CAMediaTimingFunction(name: .easeOut)
                    layer.add(shrink, forKey: "navPopOut")
                }
            }
        } else {
            btn.layer?.removeAnimation(forKey: "navPopIn")
            btn.layer?.removeAnimation(forKey: "navPopOut")
            btn.layer?.removeAnimation(forKey: "navOpacityFade")
            btn.layer?.opacity = 1.0
            btn.alphaValue = 1.0
            apply()
        }
        updateSegmentDivider(animated: useAnim)
        updateFullSlotHoverCorners()
    }

    override func layout() {
        super.layout()
        updateSegmentDivider(animated: false)
        updateFullSlotHoverCorners()
    }

    private func updateSegmentDivider(animated: Bool) {
        guard showsSegmentDivider else { return }
        let visibleNativeCount = specs.filter { !hiddenIDs.contains($0.id) }.count
        let effectiveW = max(bounds.width, currentRequiredWidth)
        let shouldShow = visibleNativeCount >= 2 && effectiveW >= SafariMetrics.glassButtonSize * 1.5
        if shouldShow {
            let div: NSView
            if let existing = segmentDividerView {
                div = existing
            } else {
                let v = NSView()
                v.wantsLayer = true
                v.alphaValue = 0.0
                addSubview(v, positioned: .above, relativeTo: stackView)
                segmentDividerView = v
                div = v
            }
            let divH: CGFloat = 17.0
            let effectiveTheme = forceSystemLightAppearance ? AdaptiveChromeTheme.defaultLight : theme
            let divColor = effectiveTheme.prefersLightInk
                ? NSColor.white.withAlphaComponent(0.22).cgColor
                : NSColor.black.withAlphaComponent(0.16).cgColor
            let centerW = bounds.width >= SafariMetrics.glassButtonSize * 1.5 ? bounds.width : effectiveW
            div.frame = NSRect(x: round(centerW * 0.5) - 0.5, y: round((bounds.height - divH) * 0.5), width: 1.0, height: divH)
            div.layer?.backgroundColor = divColor
            div.isHidden = false
            if animated && !MotionPreference.reduced {
                NSAnimationContext.runAnimationGroup { ctx in
                    ctx.duration = 0.14
                    div.animator().alphaValue = 1.0
                }
            } else {
                div.alphaValue = 1.0
            }
        } else if let div = segmentDividerView {
            if animated && !MotionPreference.reduced {
                NSAnimationContext.runAnimationGroup({ ctx in
                    ctx.duration = 0.10
                    div.animator().alphaValue = 0.0
                }, completionHandler: { [weak div] in
                    if let div, div.alphaValue <= 0.01 { div.isHidden = true }
                })
            } else {
                div.alphaValue = 0.0
                div.isHidden = true
            }
        }
    }

    // MARK: - Merged Extension Icon Slots (Free Drag & Drop into Liquid Glass Button Groups)

    private func syncStackEdgeInsets() {
        let pad = (currentRequiredWidth > 0.5) ? horizontalPadding : 0.0
        stackView.edgeInsets = NSEdgeInsets(top: 0, left: pad, bottom: 0, right: pad)
    }

    private func recalculateTotalWidth(animated: Bool) {
        let reqW = currentRequiredWidth
        let targetWidth = reqW > 0.5 ? max(SafariMetrics.glassButtonSize, reqW) : 0.0
        syncStackEdgeInsets()
        if animated {
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.18
                ctx.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                ctx.allowsImplicitAnimation = true
                self.totalWidthConstraint?.animator().constant = targetWidth
            }
        } else {
            totalWidthConstraint?.constant = targetWidth
        }
    }

    private func visibleNonPlaceholderSubviews() -> [NSView] {
        stackView.arrangedSubviews.filter { v in
            guard v !== placeholderView else { return false }
            if let btn = v as? NSButton, let id = btn.identifier?.rawValue, hiddenIDs.contains(id) {
                return false
            }
            return !v.isHidden
        }
    }

    private func rawInsertionIndex(forVisibleIndex visibleIndex: Int) -> Int {
        let visible = visibleNonPlaceholderSubviews()
        let clamped = max(0, min(visible.count, visibleIndex))
        if clamped < visible.count,
           let rawIdx = stackView.arrangedSubviews.firstIndex(where: { $0 === visible[clamped] }) {
            return rawIdx
        }
        return stackView.arrangedSubviews.count
    }

    func orderedSlotTokens() -> [String] {
        var tokens: [String] = []
        for view in stackView.arrangedSubviews {
            if view === placeholderView { continue }
            if let extBtn = view as? ExtensionToolbarIconButton {
                tokens.append("ext:\(extBtn.item.id)")
            } else if let nativeBtn = view as? NSButton, let id = nativeBtn.identifier?.rawValue {
                tokens.append("native:\(id)")
            }
        }
        return tokens
    }

    func anchorExtensionButton(forExtensionID id: String) -> NSView? {
        mergedButtons[id]
    }

    func containsMergedExtension(atWindowPoint ptInWindow: NSPoint) -> Bool {
        guard !isHidden else { return false }
        for btn in mergedButtons.values where !btn.isHidden {
            let local = btn.convert(ptInWindow, from: nil)
            if btn.bounds.contains(local) {
                return true
            }
        }
        return false
    }

    func hitMergedExtensionButton(atWindowPoint ptInWindow: NSPoint) -> (button: ExtensionToolbarIconButton, visibleIndex: Int)? {
        guard !isHidden else { return nil }
        let visible = visibleNonPlaceholderSubviews()
        for (vIdx, view) in visible.enumerated() {
            guard let extBtn = view as? ExtensionToolbarIconButton else { continue }
            let local = extBtn.convert(ptInWindow, from: nil)
            if extBtn.bounds.contains(local) {
                return (extBtn, vIdx)
            }
        }
        return nil
    }

    /// Updates already-merged extension buttons in place when the ordered extension IDs match, avoiding view churn.
    func updateMergedExtensionsInPlace(itemsByID: [String: BrowserExtensionItem], tokenOrder: [String]) -> Bool {
        let expectedIDs = tokenOrder.compactMap { token -> String? in
            guard token.hasPrefix("ext:") else { return nil }
            let id = String(token.dropFirst("ext:".count))
            return itemsByID[id] != nil ? id : nil
        }
        let currentOrderedIDs = stackView.arrangedSubviews.compactMap { ($0 as? ExtensionToolbarIconButton)?.item.id }
        guard expectedIDs == currentOrderedIDs,
              expectedIDs.count == mergedButtons.count else {
            return false
        }
        for id in expectedIDs {
            if let item = itemsByID[id], let btn = mergedButtons[id] {
                btn.update(item: item)
            }
        }
        return true
    }

    func setMergedExtensions(_ buttonsInGroup: [ExtensionToolbarIconButton], tokenOrder: [String], animated: Bool = false) {
        let previous = mergedButtons
        animateArrangedShift(animated: animated) {
            rebuildMergedExtensions(buttonsInGroup, tokenOrder: tokenOrder)
        }
        if animated, window?.isVisible == true {
            for btn in buttonsInGroup where previous[btn.item.id] !== btn { ToolbarItemMotion.popIn(btn) }
        }
        recalculateTotalWidth(animated: animated)
    }

    private func rebuildMergedExtensions(_ buttonsInGroup: [ExtensionToolbarIconButton], tokenOrder: [String]) {
        // Remove existing placeholder & old merged extension buttons
        placePlaceholder(nil)
        for (_, oldBtn) in mergedButtons {
            stackView.removeArrangedSubview(oldBtn)
            oldBtn.removeFromSuperview()
        }
        for (_, constraints) in mergedButtonConstraints {
            NSLayoutConstraint.deactivate(constraints)
        }
        mergedButtons.removeAll()
        mergedButtonConstraints.removeAll()

        // Detach native buttons temporarily so we can re-insert everything in exact persisted tokenOrder
        for spec in specs {
            if let btn = buttons[spec.id] {
                stackView.removeArrangedSubview(btn)
                btn.removeFromSuperview()
            }
        }

        let extByID = Dictionary(uniqueKeysWithValues: buttonsInGroup.map { ($0.item.id, $0) })
        var orderedViews: [NSView] = []
        var placedNative = Set<String>()
        var placedExt = Set<String>()

        for token in tokenOrder {
            if token.hasPrefix("native:") {
                let id = String(token.dropFirst("native:".count))
                if let btn = buttons[id], !placedNative.contains(id) {
                    orderedViews.append(btn)
                    placedNative.insert(id)
                }
            } else if token.hasPrefix("ext:") {
                let id = String(token.dropFirst("ext:".count))
                if let btn = extByID[id], !placedExt.contains(id) {
                    orderedViews.append(btn)
                    placedExt.insert(id)
                }
            }
        }

        for spec in specs where !placedNative.contains(spec.id) {
            if let btn = buttons[spec.id] {
                orderedViews.append(btn)
                placedNative.insert(spec.id)
            }
        }
        for btn in buttonsInGroup where !placedExt.contains(btn.item.id) {
            orderedViews.append(btn)
            placedExt.insert(btn.item.id)
        }

        let isDark = (forceSystemLightAppearance ? AdaptiveChromeTheme.defaultLight : theme).prefersLightInk
        for view in orderedViews {
            if let extBtn = view as? ExtensionToolbarIconButton {
                attachMergedExtensionButton(extBtn, atRawIndex: stackView.arrangedSubviews.count, isDark: isDark)
            } else {
                stackView.addArrangedSubview(view)
            }
        }
    }

    private func attachMergedExtensionButton(_ extBtn: ExtensionToolbarIconButton, atRawIndex rawIdx: Int, isDark: Bool) {
        extBtn.translatesAutoresizingMaskIntoConstraints = false
        let wc = extBtn.widthAnchor.constraint(equalToConstant: extensionSlotWidth)
        let hc = extBtn.heightAnchor.constraint(equalToConstant: SafariMetrics.glassButtonSize)
        NSLayoutConstraint.activate([wc, hc])
        mergedButtons[extBtn.item.id] = extBtn
        mergedButtonConstraints[extBtn.item.id] = [wc, hc]
        extBtn.applyDarkMode(isDark)
        let clampedRaw = max(0, min(stackView.arrangedSubviews.count, rawIdx))
        stackView.insertArrangedSubview(extBtn, at: clampedRaw)
    }

    func detachMergedExtensionButton(_ extBtn: ExtensionToolbarIconButton) -> Int? {
        let visible = visibleNonPlaceholderSubviews()
        let vIdx = visible.firstIndex(where: { $0 === extBtn })
        stackView.removeArrangedSubview(extBtn)
        extBtn.removeFromSuperview()
        if let constraints = mergedButtonConstraints.removeValue(forKey: extBtn.item.id) {
            NSLayoutConstraint.deactivate(constraints)
        }
        mergedButtons.removeValue(forKey: extBtn.item.id)
        extBtn.translatesAutoresizingMaskIntoConstraints = true
        recalculateTotalWidth(animated: false)
        return vIdx
    }

    func insertMergedExtensionButton(_ extBtn: ExtensionToolbarIconButton, atVisibleIndex visibleIndex: Int) {
        animateArrangedShift(animated: true) {
            placePlaceholder(nil)
            let rawIdx = rawInsertionIndex(forVisibleIndex: visibleIndex)
            let isDark = (forceSystemLightAppearance ? AdaptiveChromeTheme.defaultLight : theme).prefersLightInk
            attachMergedExtensionButton(extBtn, atRawIndex: rawIdx, isDark: isDark)
        }
        recalculateTotalWidth(animated: true)
    }

    /// `width` sizes the gap for what will land in it (a native button is wider than an extension slot).
    func setPlaceholderVisibleIndex(_ visibleIndex: Int?, animated: Bool, width: CGFloat? = nil) {
        animateArrangedShift(animated: animated) { placePlaceholder(visibleIndex, width: width) }
        recalculateTotalWidth(animated: animated)
    }

    /// The open gap's position among the visible items, if any.
    var placeholderVisibleIndex: Int? {
        guard let ph = placeholderView, ph.superview != nil,
              let raw = stackView.arrangedSubviews.firstIndex(where: { $0 === ph }) else { return nil }
        let visible = visibleNonPlaceholderSubviews()
        return stackView.arrangedSubviews[..<raw].filter { v in visible.contains(where: { $0 === v }) }.count
    }

    /// How many visible native buttons sit before the open gap: the slot a native item dropped into it takes.
    var nativeIndexAtPlaceholder: Int? {
        guard let ph = placeholderView, ph.superview != nil,
              let raw = stackView.arrangedSubviews.firstIndex(where: { $0 === ph }) else { return nil }
        let visible = visibleNonPlaceholderSubviews()
        return stackView.arrangedSubviews[..<raw].filter { v in
            v is NSButton && visible.contains(where: { $0 === v })
        }.count
    }

    func specWidth(for id: String) -> CGFloat? {
        specs.first(where: { $0.id == id })?.width
    }

    private func placePlaceholder(_ visibleIndex: Int?, width: CGFloat? = nil) {
        if let idx = visibleIndex {
            let ph: NSView
            if let existing = placeholderView {
                ph = existing
                stackView.removeArrangedSubview(existing)
                existing.removeFromSuperview()
                placeholderWidthConstraint?.constant = width ?? extensionSlotWidth
            } else {
                let spacer = NSView()
                spacer.translatesAutoresizingMaskIntoConstraints = false
                let wc = spacer.widthAnchor.constraint(equalToConstant: width ?? extensionSlotWidth)
                let hc = spacer.heightAnchor.constraint(equalToConstant: SafariMetrics.glassButtonSize)
                NSLayoutConstraint.activate([wc, hc])
                placeholderView = spacer
                placeholderWidthConstraint = wc
                ph = spacer
            }
            let rawIdx = rawInsertionIndex(forVisibleIndex: idx)
            stackView.insertArrangedSubview(ph, at: max(0, min(stackView.arrangedSubviews.count, rawIdx)))
        } else {
            guard let existing = placeholderView else { return }
            stackView.removeArrangedSubview(existing)
            existing.removeFromSuperview()
            if let wc = placeholderWidthConstraint {
                wc.isActive = false
            }
            placeholderView = nil
            placeholderWidthConstraint = nil
        }
    }

    func insertionVisibleIndex(forWindowPoint ptInWindow: NSPoint, currentVisibleIndex: Int?) -> Int {
        let visible = visibleNonPlaceholderSubviews()
        guard !visible.isEmpty else { return 0 }
        let ptInStack = stackView.convert(ptInWindow, from: nil)

        if let cur = currentVisibleIndex {
            // Stable hysteresis around the open placeholder gap between visible[cur-1] and visible[cur]
            if cur > 0 {
                let leftMidX = visible[cur - 1].frame.midX
                if ptInStack.x < leftMidX - 3.0 {
                    var target = 0
                    for v in visible where v.frame.midX < ptInStack.x {
                        target += 1
                    }
                    return min(cur - 1, target)
                }
            }
            if cur < visible.count {
                let rightMidX = visible[cur].frame.midX
                if ptInStack.x > rightMidX + 3.0 {
                    var target = 0
                    for v in visible where v.frame.midX < ptInStack.x {
                        target += 1
                    }
                    return max(cur + 1, target)
                }
            }
            return max(0, min(visible.count, cur))
        }

        var idx = 0
        for v in visible where v.frame.midX < ptInStack.x {
            idx += 1
        }
        return max(0, min(visible.count, idx))
    }

    func mergedExtensionRect(forExtensionID id: String, in overlay: NSView) -> NSRect? {
        guard let btn = mergedButtons[id] else { return nil }
        return btn.convert(btn.bounds, to: overlay)
    }

    private func updateFullSlotHoverCorners() {
        // Hover is a full circle as tall as the capsule, centred on the glyph and kept inside the capsule, so an end
        // button's circle sits flush against the capsule's rounded end (back/forward halves, the tab-groups chevron).
        // Title buttons ("Private") keep a capsule-tall pill across their slot.
        let visible = stackView.arrangedSubviews.filter { !$0.isHidden && $0.frame.width > 0.5 }
        for (i, v) in visible.enumerated() {
            guard let btn = v as? HoverableToolbarGlyphButton else { continue }
            let first = i == 0, last = i == visible.count - 1
            let cap = btn.convert(bounds, from: self)
            guard cap.width > 0.5, cap.height > 0.5 else { continue }
            let d = min(cap.height, cap.width)
            var r: CGRect
            if btn.imagePosition == .noImage {
                let minX = first ? cap.minX : btn.bounds.minX
                let maxX = last ? cap.maxX : btn.bounds.maxX
                r = CGRect(x: minX, y: cap.midY - d / 2.0, width: max(d, maxX - minX), height: d)
            } else {
                let cx = btn.bounds.midX + btn.imageOffsetX
                var x = cx - d / 2.0
                x = min(max(x, cap.minX), cap.maxX - d)
                r = CGRect(x: x, y: cap.midY - d / 2.0, width: d, height: d)
            }
            if btn.hoverCircleFrame != r { btn.hoverCircleFrame = r }
        }
    }

    func apply(theme: AdaptiveChromeTheme, animated: Bool) {
        self.theme = forceSystemLightAppearance ? .defaultLight : theme
        updateAppearance(animated: animated, forceButtons: false)
    }

    private func applyInteractiveHDRLift(to gv: NSGlassEffectView, disabled: Bool) {
        if #available(macOS 26.0, *) {
            let targetRange: CALayer.DynamicRange = disabled ? .standard : .constrainedHigh
            if gv.layer?.preferredDynamicRange != targetRange {
                gv.layer?.preferredDynamicRange = targetRange
            }
        }
        guard !disabled else { return }
        func lift(_ layer: CALayer?) {
            guard let layer else { return }
            if let fs = layer.filters as? [NSObject] {
                for f in fs {
                    let type = (f.value(forKey: "type") as? String) ?? ""
                    let name = (f.value(forKey: "name") as? String) ?? type
                    if type == "glassBackground" {
                        if let cur = f.value(forKey: "inputMaxHeadroom") as? Double, cur < 1.44 {
                            layer.setValue(1.45, forKeyPath: "filters.\(name).inputMaxHeadroom")
                        }
                    } else if type == "vibrantColorMatrix",
                              let cur = f.value(forKey: "inputClamp") as? Double,
                              cur < 1.44 {
                        layer.setValue(1.45, forKeyPath: "filters.\(name).inputClamp")
                    }
                }
            }
            for sub in layer.sublayers ?? [] {
                lift(sub)
            }
        }
        lift(gv.layer)
    }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        guard window != nil, #available(macOS 26.0, *), let gv = glassView as? NSGlassEffectView else { return }
        DispatchQueue.main.async { [weak self, weak gv] in
            guard let self, let gv else { return }
            self.applyInteractiveHDRLift(to: gv, disabled: BrowserSettings.shared.isToolbarGlassHDRDisabled)
        }
    }

    private func updateAppearance() {
        updateAppearance(animated: false, forceButtons: true)
    }

    private func updateAppearance(animated: Bool, forceButtons: Bool) {
        let effectiveTheme = forceSystemLightAppearance ? AdaptiveChromeTheme.defaultLight : theme
        let hdrDisabled = BrowserSettings.shared.isToolbarGlassHDRDisabled
        let baseTint = forceSystemLightAppearance ? nil : effectiveTheme.glassTintColor
        let resolvedTint: NSColor? = {
            if hdrDisabled {
                return baseTint ?? (effectiveTheme.prefersLightInk
                    ? NSColor(srgbRed: 0.28, green: 0.28, blue: 0.31, alpha: 0.42)
                    : NSColor.black.withAlphaComponent(0.065))
            }
            return baseTint
        }()
        let inkChanged = (lastAppliedButtonInk != effectiveTheme.prefersLightInk)
        let targetAppearance = effectiveTheme.preferredAppearance
        if inkChanged || glassView.appearance?.name != targetAppearance?.name {
            glassView.appearance = targetAppearance
        }
        if #available(macOS 26.0, *), let gv = glassView as? NSGlassEffectView {
            let targetTintCG = resolvedTint?.cgColor
            if lastAppliedGlassTintCG != targetTintCG {
                lastAppliedGlassTintCG = targetTintCG
                gv.tintColor = resolvedTint
            }
            if hdrDisabled || (lastAppliedGlassHDRDisabled == true && !hdrDisabled) {
                lastAppliedGlassHDRDisabled = hdrDisabled
                HDRColorFactory.applyToolbarGlassHDRPolicy(
                    disabled: hdrDisabled,
                    recursivelyTo: gv.layer
                )
            } else if lastAppliedGlassHDRDisabled == nil {
                lastAppliedGlassHDRDisabled = hdrDisabled
            }
            applyInteractiveHDRLift(to: gv, disabled: hdrDisabled)
        }

        if inkChanged || forceButtons {
            lastAppliedButtonInk = effectiveTheme.prefersLightInk
            updateSegmentDivider(animated: false)
            sdrOutlineView.apply(enabled: hdrDisabled, isDark: effectiveTheme.prefersLightInk)

            for spec in specs {
                guard let btn = buttons[spec.id] as? HoverableToolbarGlyphButton else { continue }
                let enabled = enabledState[spec.id] ?? true
                let active = activeState[spec.id] ?? false
                if let title = spec.title {
                    let textCol = effectiveTheme.prefersLightInk
                        ? NSColor.white.withAlphaComponent(0.68)
                        : NSColor(srgbRed: 0.49, green: 0.49, blue: 0.51, alpha: 1.0)
                    btn.attributedTitle = NSAttributedString(string: title, attributes: [
                        .font: NSFont.systemFont(ofSize: spec.pointSize, weight: spec.weight),
                        .foregroundColor: textCol
                    ])
                } else {
                    if let overrideColor = tintColorOverrides[spec.id] {
                        btn.contentTintColor = overrideColor
                    } else {
                        let normalInk: NSColor = spec.fullContrastInk
                            ? (effectiveTheme.prefersLightInk ? NSColor.white : NSColor.black)
                            : effectiveTheme.primaryInkColor
                        btn.contentTintColor = enabled
                            ? (active ? HDRColorFactory.accentColor(for: window?.screen) : normalInk)
                            : effectiveTheme.disabledInkColor
                    }
                }
                btn.hoverBackgroundColor = effectiveTheme.prefersLightInk
                    ? NSColor.white.withAlphaComponent(0.12)
                    : NSColor.black.withAlphaComponent(0.06)
                btn.pressedBackgroundColor = effectiveTheme.prefersLightInk
                    ? NSColor.white.withAlphaComponent(0.20)
                    : NSColor.black.withAlphaComponent(0.11)
            }
            for extBtn in mergedButtons.values {
                extBtn.applyDarkMode(effectiveTheme.prefersLightInk)
            }
        } else {
            sdrOutlineView.apply(enabled: hdrDisabled, isDark: effectiveTheme.prefersLightInk)
        }
    }

    func hitNativeButton(atWindowPoint ptInWindow: NSPoint) -> (id: String, button: NSButton, visibleIndex: Int)? {
        guard !isHidden else { return nil }
        let visible = visibleNonPlaceholderSubviews()
        for (vIdx, view) in visible.enumerated() {
            guard let btn = view as? NSButton,
                  let id = btn.identifier?.rawValue,
                  !hiddenIDs.contains(id) else { continue }
            let local = btn.convert(ptInWindow, from: nil)
            if btn.bounds.contains(local) {
                return (id, btn, vIdx)
            }
        }
        return nil
    }

    func visibleNativeIDsInOrder() -> [String] {
        var result: [String] = []
        for view in stackView.arrangedSubviews {
            guard view !== placeholderView,
                  let btn = view as? NSButton,
                  let id = btn.identifier?.rawValue,
                  !hiddenIDs.contains(id),
                  !btn.isHidden else { continue }
            result.append(id)
        }
        return result
    }

    func setNativeButtonDragging(_ dragging: Bool, for id: String) {
        buttons[id]?.alphaValue = dragging ? 0.22 : 1.0
    }

    func applyNativeButtonOrder(_ orderedIDs: [String], animated: Bool = false) {
        // Reorder native buttons in stackView while preserving positions of any merged extension buttons.
        var nativeSlots: [Int] = []
        for (idx, v) in stackView.arrangedSubviews.enumerated() {
            if v is NSButton {
                nativeSlots.append(idx)
            }
        }
        guard !nativeSlots.isEmpty else { return }

        var desiredButtons: [NSButton] = []
        var seen = Set<String>()
        for id in orderedIDs {
            if let btn = buttons[id], !seen.contains(id) {
                desiredButtons.append(btn)
                seen.insert(id)
            }
        }
        for spec in specs where !seen.contains(spec.id) {
            if let btn = buttons[spec.id] {
                desiredButtons.append(btn)
                seen.insert(spec.id)
            }
        }

        // Rebuild arranged subviews preserving extension slots
        let currentViews = stackView.arrangedSubviews
        var rebuilt: [NSView] = []
        var nativeCursor = 0
        for v in currentViews {
            if v is NSButton {
                if nativeCursor < desiredButtons.count {
                    rebuilt.append(desiredButtons[nativeCursor])
                    nativeCursor += 1
                }
            } else {
                rebuilt.append(v)
            }
        }
        while nativeCursor < desiredButtons.count {
            rebuilt.append(desiredButtons[nativeCursor])
            nativeCursor += 1
        }

        // Skip if order is already identical
        if rebuilt.count == currentViews.count && zip(rebuilt, currentViews).allSatisfy({ $0 === $1 }) {
            return
        }

        animateArrangedShift(animated: animated) {
            for v in currentViews {
                stackView.removeArrangedSubview(v)
                v.removeFromSuperview()
            }
            for v in rebuilt {
                stackView.addArrangedSubview(v)
            }
        }
        updateFullSlotHoverCorners()
    }

    /// Runs a change to the arranged views and slides every view that moved from where it was on screen to its
    /// new slot (FLIP). An NSStackView re-arranges in one step, so without this a reorder, a drag placeholder
    /// opening or moving, or a dropped icon would make its neighbours jump. Additive, so a slide that is cut short
    /// by the next change continues from where it is.
    private func animateArrangedShift(animated: Bool, _ change: () -> Void) {
        guard animated, !MotionPreference.reduced, window?.isVisible == true else {
            change()
            return
        }
        var before: [ObjectIdentifier: CGPoint] = [:]
        for v in stackView.arrangedSubviews {
            guard let l = v.layer else { continue }
            before[ObjectIdentifier(v)] = l.presentation()?.position ?? l.position
        }
        change()
        stackView.layoutSubtreeIfNeeded()
        for v in stackView.arrangedSubviews {
            guard let l = v.layer, let old = before[ObjectIdentifier(v)] else { continue }
            let dx = old.x - l.position.x, dy = old.y - l.position.y
            l.removeAnimation(forKey: "sxReorderShift")
            guard abs(dx) > 0.5 || abs(dy) > 0.5 else { continue }
            let a = CABasicAnimation(keyPath: "position")
            a.preferFullRefreshRate()
            a.isAdditive = true
            a.fromValue = NSValue(point: NSPoint(x: dx, y: dy))
            a.toValue = NSValue(point: .zero)
            a.duration = 0.2
            a.timingFunction = CAMediaTimingFunction(controlPoints: 0.2, 0.8, 0.2, 1.0)
            l.add(a, forKey: "sxReorderShift")
        }
    }

    func nativeInsertionIndex(forWindowPoint ptInWindow: NSPoint, excludingID: String? = nil) -> Int {
        let visibleNative = visibleNonPlaceholderSubviews().compactMap { v -> NSButton? in
            guard let btn = v as? NSButton,
                  let id = btn.identifier?.rawValue,
                  id != excludingID else { return nil }
            return btn
        }
        let ptInStack = stackView.convert(ptInWindow, from: nil)
        var idx = 0
        for btn in visibleNative where btn.frame.midX < ptInStack.x {
            idx += 1
        }
        return idx
    }

    func setCustomizeWiggle(_ active: Bool, basePhase: Double = 0.0) {
        let visibleViews = stackView.arrangedSubviews.filter { !$0.isHidden && $0 !== placeholderView }
        for (idx, view) in visibleViews.enumerated() {
            let phase = basePhase + Double(idx) * 0.14
            if let extBtn = view as? ExtensionToolbarIconButton {
                extBtn.setCustomizeWiggle(active, phase: phase)
                continue
            }
            view.wantsLayer = true
            guard let layer = view.layer else { continue }
            layer.removeAnimation(forKey: "sxCustomizeWiggleX")
            guard active else { continue }

            let anim = CAKeyframeAnimation(keyPath: "transform.translation.x")
            anim.values = [0.0, -1.7, 1.7, 0.0]
            anim.keyTimes = [0.0, 0.25, 0.75, 1.0]
            anim.timingFunctions = [
                CAMediaTimingFunction(name: .easeOut),
                CAMediaTimingFunction(name: .easeInEaseOut),
                CAMediaTimingFunction(name: .easeIn)
            ]
            anim.duration = 0.72
            anim.timeOffset = phase
            anim.repeatCount = .infinity
            layer.add(anim, forKey: "sxCustomizeWiggleX")
        }
    }

    var dropTargetSpecIDs: Set<String> = [] {
        didSet {
            if dropTargetSpecIDs.isEmpty {
                unregisterDraggedTypes()
            } else {
                registerForDraggedTypes([.URL, .fileURL, .string])
            }
        }
    }
    var onDropURLOnSpec: ((String, URL) -> Void)?
    private var dragHighlightedSpecID: String?

    private func dropSpecID(atWindowPoint loc: NSPoint) -> String? {
        guard !dropTargetSpecIDs.isEmpty else { return nil }
        for id in dropTargetSpecIDs {
            guard !hiddenIDs.contains(id), let btn = buttons[id], !btn.isHidden else { continue }
            let pt = btn.convert(loc, from: nil)
            if btn.bounds.contains(pt) {
                return id
            }
        }
        return nil
    }

    private func setDragHighlightedSpec(_ id: String?) {
        guard dragHighlightedSpecID != id else { return }
        if let prev = dragHighlightedSpecID, let btn = buttons[prev] as? HoverableToolbarGlyphButton {
            btn.setExternalHoverHighlight(false)
        }
        dragHighlightedSpecID = id
        if let id, let btn = buttons[id] as? HoverableToolbarGlyphButton {
            btn.setExternalHoverHighlight(true)
        }
    }

    override func draggingEntered(_ sender: NSDraggingInfo) -> NSDragOperation {
        guard CompactTabAddressBar.extractDroppedURL(from: sender.draggingPasteboard) != nil,
              let id = dropSpecID(atWindowPoint: sender.draggingLocation) else {
            setDragHighlightedSpec(nil)
            return []
        }
        setDragHighlightedSpec(id)
        return .copy
    }

    override func draggingUpdated(_ sender: NSDraggingInfo) -> NSDragOperation {
        guard CompactTabAddressBar.extractDroppedURL(from: sender.draggingPasteboard) != nil,
              let id = dropSpecID(atWindowPoint: sender.draggingLocation) else {
            setDragHighlightedSpec(nil)
            return []
        }
        setDragHighlightedSpec(id)
        return .copy
    }

    override func draggingExited(_ sender: NSDraggingInfo?) {
        setDragHighlightedSpec(nil)
    }

    override func draggingEnded(_ sender: NSDraggingInfo) {
        setDragHighlightedSpec(nil)
    }

    override func performDragOperation(_ sender: NSDraggingInfo) -> Bool {
        let hitID = dropSpecID(atWindowPoint: sender.draggingLocation)
        setDragHighlightedSpec(nil)
        guard let hitID,
              let url = CompactTabAddressBar.extractDroppedURL(from: sender.draggingPasteboard) else {
            return false
        }
        onDropURLOnSpec?(hitID, url)
        return true
    }

    @objc private func handleButtonClick(_ sender: NSButton) {
        guard let id = sender.identifier?.rawValue,
              enabledState[id] ?? true else { return }
        actions[id]?()
    }
}

private final class OffsetGlyphButtonCell: NSButtonCell {
    var imageOffsetX: CGFloat = 0.0

    override func drawImage(_ image: NSImage, withFrame frame: NSRect, in controlView: NSView) {
        var adjusted = frame
        adjusted.origin.x += imageOffsetX
        super.drawImage(image, withFrame: adjusted, in: controlView)
    }
}

final class HoverableToolbarGlyphButton: NSButton {
    override class var cellClass: AnyClass? {
        get { OffsetGlyphButtonCell.self }
        set { }
    }

    override var intrinsicContentSize: NSSize {
        // Capsule glyph buttons carry explicit width/height constraints; skipping NSButton's intrinsic size
        // measurement prevents macOS 27's SwiftUI ResolvedTextFilter from firing on every contentTintColor update.
        imagePosition == .imageOnly
            ? NSSize(width: NSView.noIntrinsicMetric, height: NSView.noIntrinsicMetric)
            : super.intrinsicContentSize
    }

    var imageOffsetX: CGFloat = 0.0 {
        didSet {
            (cell as? OffsetGlyphButtonCell)?.imageOffsetX = imageOffsetX
            needsDisplay = true
        }
    }
    var hoverPillSize: NSSize? {
        didSet { needsLayout = true }
    }
    var hoverPillOffsetX: CGFloat = 0.0 {
        didSet { needsLayout = true }
    }
    var fullSlotHover: Bool = false {
        didSet { needsLayout = true }
    }
    /// How far the hover reaches past this button to fill its whole slot in the capsule: the capsule's side padding
    /// for the first / last button, and the vertical gap to the capsule's edges. Nil keeps the inset circle.
    var slotHoverExpansion: NSEdgeInsets? {
        didSet { needsLayout = true }
    }
    /// Hover shape in this button's coordinates, set by the owning capsule (a capsule-tall circle). Wins over the
    /// older per-button shapes below.
    var hoverCircleFrame: CGRect? {
        didSet { needsLayout = true }
    }
    var fullSlotMaskedCorners: CACornerMask = [.layerMinXMinYCorner, .layerMinXMaxYCorner, .layerMaxXMinYCorner, .layerMaxXMaxYCorner] {
        didSet {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            hoverCircleLayer.maskedCorners = fullSlotMaskedCorners
            CATransaction.commit()
        }
    }
    var hoverBackgroundColor: NSColor = NSColor.black.withAlphaComponent(0.06) {
        didSet {
            updateHighlightLayerColor()
        }
    }
    var pressedBackgroundColor: NSColor = NSColor.black.withAlphaComponent(0.11) {
        didSet {
            updateHighlightLayerColor()
        }
    }
    var longPressMenuProvider: (() -> NSMenu?)?
    var longPressDelay: TimeInterval = 0.35
    private let hoverCircleLayer = CALayer()
    private var trackingArea: NSTrackingArea?
    private var isHovered = false
    private var isPressedHighlight = false

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.masksToBounds = false
        hoverCircleLayer.cornerRadius = 15.0
        hoverCircleLayer.cornerCurve = .continuous
        hoverCircleLayer.backgroundColor = NSColor.clear.cgColor
        hoverCircleLayer.zPosition = -1
        layer?.addSublayer(hoverCircleLayer)
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    override func layout() {
        super.layout()
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        if var r = hoverCircleFrame {
            // Revealing a hidden slot can change its height after the capsule
            // measured it. Centre on the glyph using the final button bounds.
            r.origin.y = bounds.midY - r.height / 2
            hoverCircleLayer.frame = r
            hoverCircleLayer.cornerRadius = min(r.width, r.height) / 2.0
            hoverCircleLayer.maskedCorners = [.layerMinXMinYCorner, .layerMinXMaxYCorner, .layerMaxXMinYCorner, .layerMaxXMaxYCorner]
        } else if fullSlotHover {
            hoverCircleLayer.frame = bounds
            hoverCircleLayer.cornerRadius = bounds.height / 2.0
            hoverCircleLayer.maskedCorners = fullSlotMaskedCorners
        } else if let e = slotHoverExpansion {
            // Vertical reach is measured live: the button is shorter than the capsule it sits centred in.
            let v = max(0, (SafariMetrics.glassButtonSize - bounds.height) / 2.0)
            let r = CGRect(x: -e.left, y: -v, width: bounds.width + e.left + e.right, height: bounds.height + v * 2.0)
            hoverCircleLayer.frame = r
            hoverCircleLayer.cornerRadius = min(SafariMetrics.glassButtonCornerRadius, r.height / 2.0, r.width / 2.0)
            hoverCircleLayer.maskedCorners = fullSlotMaskedCorners
        } else if let pillSize = hoverPillSize {
            let w = pillSize.width
            let h = pillSize.height
            hoverCircleLayer.frame = CGRect(
                x: (bounds.midX + hoverPillOffsetX - w / 2.0),
                y: (bounds.midY - h / 2.0),
                width: w,
                height: h
            )
            hoverCircleLayer.cornerRadius = min(w, h) / 2.0
            hoverCircleLayer.maskedCorners = [.layerMinXMinYCorner, .layerMinXMaxYCorner, .layerMaxXMinYCorner, .layerMaxXMaxYCorner]
        } else {
            let d: CGFloat = min(28.0, min(bounds.width, bounds.height) - 4.0)
            hoverCircleLayer.frame = CGRect(
                x: ((bounds.width - d) / 2.0).rounded(),
                y: ((bounds.height - d) / 2.0).rounded(),
                width: d,
                height: d
            )
            hoverCircleLayer.cornerRadius = d / 2.0
            hoverCircleLayer.maskedCorners = [.layerMinXMinYCorner, .layerMinXMaxYCorner, .layerMaxXMinYCorner, .layerMaxXMaxYCorner]
        }
        CATransaction.commit()
    }

    override func updateTrackingAreas() {
        super.updateTrackingAreas()
        if let trackingArea { removeTrackingArea(trackingArea) }
        let area = NSTrackingArea(
            rect: bounds,
            options: [.mouseEnteredAndExited, .activeInKeyWindow, .inVisibleRect],
            owner: self,
            userInfo: nil
        )
        addTrackingArea(area)
        trackingArea = area
    }

    override var mouseDownCanMoveWindow: Bool {
        !isEnabled
    }

    private func updateHighlightLayerColor() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        if isPressedHighlight {
            hoverCircleLayer.backgroundColor = pressedBackgroundColor.cgColor
        } else if isHovered {
            hoverCircleLayer.backgroundColor = hoverBackgroundColor.cgColor
        } else {
            hoverCircleLayer.backgroundColor = NSColor.clear.cgColor
        }
        CATransaction.commit()
    }

    private func syncHoverAfterTracking() {
        guard let win = window else {
            isHovered = false
            updateHighlightLayerColor()
            return
        }
        let ptInWin = win.mouseLocationOutsideOfEventStream
        let pt = convert(ptInWin, from: nil)
        isHovered = isEnabled && bounds.contains(pt)
        updateHighlightLayerColor()
    }

    func setPressedHighlight(_ pressed: Bool) {
        isPressedHighlight = pressed
        updateHighlightLayerColor()
    }

    func presentAttachedMenu(_ menu: NSMenu) {
        guard !menu.items.isEmpty else { return }
        setPressedHighlight(true)
        let popupY: CGFloat = isFlipped ? (bounds.height + 2.0) : -2.0
        menu.popUp(positioning: nil, at: NSPoint(x: 0, y: popupY), in: self)
        setPressedHighlight(false)
        syncHoverAfterTracking()
    }

    override func mouseDown(with event: NSEvent) {
        guard longPressMenuProvider != nil else {
            super.mouseDown(with: event)
            return
        }
        guard isEnabled, let win = window else { return }

        setPressedHighlight(true)
        let deadline = Date(timeIntervalSinceNow: max(0.05, longPressDelay))
        var isInside = true
        var flexRecognizers: [NSGestureRecognizer] = []
        var ancestor: NSView? = superview
        while let cur = ancestor {
            flexRecognizers.append(contentsOf: cur.gestureRecognizers.filter { $0.name == "AppKit.FlexiGlass" })
            if #available(macOS 26.0, *), cur is NSGlassEffectView { break }
            ancestor = cur.superview
        }

        while let next = win.nextEvent(
            matching: [.leftMouseUp, .leftMouseDragged],
            until: deadline,
            inMode: .eventTracking,
            dequeue: true
        ) {
            let pt = convert(next.locationInWindow, from: nil)
            isInside = bounds.insetBy(dx: -4, dy: -4).contains(pt)
            if next.type == .leftMouseUp {
                flexRecognizers.forEach { $0.mouseUp(with: next) }
                setPressedHighlight(false)
                let clicked = bounds.contains(pt)
                syncHoverAfterTracking()
                if clicked {
                    sendAction(action, to: target)
                }
                return
            }
            flexRecognizers.forEach { $0.mouseDragged(with: next) }
            setPressedHighlight(isInside)
        }

        if isInside, let menu = longPressMenuProvider?(), !menu.items.isEmpty {
            let cancelSel = NSSelectorFromString("mouseCancelled:")
            for gr in flexRecognizers where gr.responds(to: cancelSel) {
                gr.perform(cancelSel, with: event)
            }
            presentAttachedMenu(menu)
            return
        }

        while let next = win.nextEvent(
            matching: [.leftMouseUp, .leftMouseDragged],
            until: .distantFuture,
            inMode: .eventTracking,
            dequeue: true
        ) {
            let pt = convert(next.locationInWindow, from: nil)
            let insideNow = bounds.contains(pt)
            setPressedHighlight(insideNow)
            if next.type == .leftMouseUp {
                flexRecognizers.forEach { $0.mouseUp(with: next) }
                setPressedHighlight(false)
                syncHoverAfterTracking()
                if insideNow {
                    sendAction(action, to: target)
                }
                return
            }
            flexRecognizers.forEach { $0.mouseDragged(with: next) }
        }
    }

    override func mouseEntered(with event: NSEvent) {
        guard isEnabled else { return }
        isHovered = true
        updateHighlightLayerColor()
    }

    override func mouseExited(with event: NSEvent) {
        isHovered = false
        updateHighlightLayerColor()
    }

    func setExternalHoverHighlight(_ highlighted: Bool) {
        isHovered = highlighted
        updateHighlightLayerColor()
    }
}

/// Wraps a toolbar glass capsule in a native macOS 27 `NSGlassEffectContainerView` (`spacing = 0` to prevent
/// unwanted glass blob fusion during hide/show animations while keeping GPU batch rendering).
final class GlassToolbarClusterView: NSView {
    private let stackView = NSStackView()
    private let containerView: NSView

    init(spacing: CGFloat = 0, mergeSpacing: CGFloat = 0) {
        if #available(macOS 26.0, *), mergeSpacing > 0 {
            let gcv = NSGlassEffectContainerView()
            gcv.spacing = mergeSpacing
            self.containerView = gcv
        } else {
            self.containerView = NSView()
        }
        super.init(frame: .zero)

        translatesAutoresizingMaskIntoConstraints = false
        setContentHuggingPriority(.required, for: .horizontal)
        setContentCompressionResistancePriority(.defaultLow, for: .horizontal)

        containerView.translatesAutoresizingMaskIntoConstraints = false
        addSubview(containerView)
        NSLayoutConstraint.activate([
            containerView.leadingAnchor.constraint(equalTo: leadingAnchor),
            containerView.trailingAnchor.constraint(equalTo: trailingAnchor),
            containerView.topAnchor.constraint(equalTo: topAnchor),
            containerView.bottomAnchor.constraint(equalTo: bottomAnchor)
        ])

        stackView.orientation = .horizontal
        stackView.alignment = .centerY
        stackView.spacing = spacing
        stackView.setContentHuggingPriority(.required, for: .horizontal)
        stackView.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)

        if #available(macOS 26.0, *), let gcv = containerView as? NSGlassEffectContainerView {
            stackView.translatesAutoresizingMaskIntoConstraints = true
            stackView.autoresizingMask = [.width, .height]
            gcv.contentView = stackView
        } else {
            stackView.translatesAutoresizingMaskIntoConstraints = false
            containerView.addSubview(stackView)
            NSLayoutConstraint.activate([
                stackView.leadingAnchor.constraint(equalTo: containerView.leadingAnchor),
                stackView.trailingAnchor.constraint(equalTo: containerView.trailingAnchor),
                stackView.topAnchor.constraint(equalTo: containerView.topAnchor),
                stackView.bottomAnchor.constraint(equalTo: containerView.bottomAnchor)
            ])
        }
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not supported")
    }

    func addArrangedView(_ view: NSView) {
        stackView.addArrangedSubview(view)
    }
}

/// Small enter/leave motions for toolbar items that appear or go away (Safari's gentle bloom, no bounce).
enum ToolbarItemMotion {
    static func popIn(_ view: NSView) {
        guard !MotionPreference.reduced else { return }
        view.wantsLayer = true
        guard let layer = view.layer else { return }
        let b = view.bounds
        var t = CATransform3DMakeTranslation(b.midX, b.midY, 0)
        t = CATransform3DScale(t, 0.84, 0.84, 1)
        t = CATransform3DTranslate(t, -b.midX, -b.midY, 0)
        let spring = CASpringAnimation(keyPath: "transform")
        spring.preferFullRefreshRate()
        spring.mass = 1.0
        spring.stiffness = 620.0
        spring.damping = 49.8
        spring.fromValue = NSValue(caTransform3D: t)
        spring.toValue = NSValue(caTransform3D: CATransform3DIdentity)
        spring.duration = spring.settlingDuration
        layer.add(spring, forKey: "sxItemPopIn")
        let fade = CABasicAnimation(keyPath: "opacity")
        fade.preferFullRefreshRate()
        fade.fromValue = 0.0
        fade.toValue = 1.0
        fade.duration = 0.16
        fade.timingFunction = CAMediaTimingFunction(name: .easeOut)
        layer.add(fade, forKey: "sxItemFadeIn")
    }

    static func fadeOutAndRemove(_ view: NSView) {
        guard !MotionPreference.reduced, view.window != nil else {
            view.removeFromSuperview()
            return
        }
        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.12
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            view.animator().alphaValue = 0
        }, completionHandler: {
            view.removeFromSuperview()
            view.alphaValue = 1
        })
    }
}
