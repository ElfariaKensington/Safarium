import AppKit

/// Exact 1:1 macOS 27.3 Safari layout & visual metrics verified live against `/Applications/Safari.app`
/// at `1200 × 800 pt` (`Reference/VisualDiffAudit.md` + `Reference/Screenshots/comparisons/strip_01..05`).
enum SafariMetrics {
    // MARK: - Window & Unified Toolbar Chrome
    static let windowCornerRadius: CGFloat = 26.0
    static let defaultWindowWidth: CGFloat = 1200.0
    static let defaultWindowHeight: CGFloat = 800.0
    static let minWindowWidth: CGFloat = 834.0
    static let minWindowHeight: CGFloat = 460.0

    /// Exact native macOS 27.3 unified NSToolbar height (`y = 0..52 pt`) + 0.5pt bottom hairline.
    /// Verified live via AX + 2x Retina pixel scan: controls sit symmetrically at `y = 8..44 pt` (`8 pt` top/bottom).
    static let toolbarHeight: CGFloat = 52.0
    static let backgroundExtensionBleedHeight: CGFloat = 52.0

    // MARK: - Native Traffic Lights (owned by unified NSToolbar: 16x16pt at x=18, 41, 64; y=18; 23pt pitch)
    static let trafficLightTrailingEdge: CGFloat = 80.0

    // MARK: - Unified Equal-Height Liquid Glass Capsules & Tab Track (`36 pt` tall, `18 pt` radius, `y = 8..44`)
    static let glassButtonSize: CGFloat = 36.0
    static let glassButtonCornerRadius: CGFloat = 18.0
    static let glassButtonTopInset: CGFloat = 8.0
    static let glassContainerMergeSpacing: CGFloat = 0.0

    static let leftGroup1StartX: CGFloat = 95.0
    static let sidebarCapsuleWidth: CGFloat = 64.0
    static let backButtonWidth: CGFloat = 36.0
    static let backForwardCapsuleWidth: CGFloat = 72.0
    static let leftGroupInterGap: CGFloat = 7.5
    static let rightCapsuleWidth: CGFloat = 148.0
    static let rightGroupTrailingMargin: CGFloat = 8.0

    // MARK: - Unified Address Bar & Multi-Tab Track (36 pt outer track, 30 pt inner active pill inset 3 pt)
    static let tabBarTopInset: CGFloat = 8.0
    static let tabPillHeight: CGFloat = 36.0
    static let tabPillCornerRadius: CGFloat = 18.0
    static let tabInnerInset: CGFloat = 3.0
    static let tabInnerHeight: CGFloat = 30.0
    static let tabInnerCornerRadius: CGFloat = 15.0
    static let tabPillSpacing: CGFloat = 1.0
    static let pinnedGroupGap: CGFloat = 4.0
    static let activePillMinWidth: CGFloat = 220.0
    static let activePillSingleTabWidth: CGFloat = 290.0
    static let activePillSingleTabSidebarWidth: CGFloat = 280.0
    static let activePillFocusedMinWidth: CGFloat = 360.0
    static let activePillFocusedMaxWidth: CGFloat = 520.0
    static let inactiveTabMinWidth: CGFloat = 58.0
    static let inactiveTabFaviconOnlyThreshold: CGFloat = 84.0
    static let fieldIconSize: CGFloat = 16.0
    static let fieldIconBadgeSize: CGFloat = 20.0
    static let addressFieldHeight: CGFloat = 28.0
    static let assistantButtonWidth: CGFloat = 22.0
    static let assistantButtonHeight: CGFloat = 28.0

    /// Exact macOS 27.3 Safari responsive Compact tab natural width: `max(280, round(contentW * 290/1200))`.
    /// Verified at w=800..1000->280, 1200->290, 1440->348, 1600->387, sidebar-open 1200 (content 960)->280.
    static func compactNaturalTabWidth(forContentWidth contentWidth: CGFloat) -> CGFloat {
        let clamped = max(320.0, contentWidth)
        return max(activePillSingleTabSidebarWidth, round(clamped * (290.0 / 1200.0)))
    }

    /// Exact macOS 27.3 Safari Compact active tab minimum reservation when tabs fill the available slot:
    /// `min(280, floor(slotW / 3))`. Verified at 800->132, 1000->199, 1200->265, 1440->280, 1600->280.
    static func compactActiveMinWidth(forAvailableSlotWidth slotWidth: CGFloat) -> CGFloat {
        guard slotWidth > 0 else { return 0 }
        return min(activePillSingleTabSidebarWidth, floor(slotWidth / 3.0))
    }

    /// Exact macOS 27.3 Safari Separate / Vertical address bar width (`~36.5%` of content width, clamped to 280..540).
    static func standaloneAddressBarWidth(forContentWidth contentWidth: CGFloat, availableWidth: CGFloat) -> CGFloat {
        let desired = max(280.0, min(540.0, round(contentWidth * 0.365) + 40.0))
        return min(availableWidth, desired)
    }

    // MARK: - Measured macOS 27.3 Safari Animation Curves & Durations (120fps ScreenCaptureKit Verified)
    static let tabReflowDuration: TimeInterval = 0.27
    /// Unified critically damped duration for tab switching and synchronized back/forward toolbar morphing.
    static let tabSwitchTransitionDuration: TimeInterval = 0.25
    static func tabReflowTimingFunction() -> CAMediaTimingFunction {
        // Matches Safari's critically damped spring (ζ=1.0, ω≈28.5 rad/s: 49% @ 58ms, 79% @ 100ms, 96% @ 167ms, 99.8% @ 250ms).
        CAMediaTimingFunction(controlPoints: 0.16, 1.0, 0.30, 1.0)
    }
    static let sidebarSlideDuration: CFTimeInterval = 0.35
    static let sidebarSpringOmega: Double = 20.5
    /// Normalized critically damped spring progress `0...1` for `t in 0...duration` (zero overshoot, silky tail).
    static func criticallyDampedProgress(elapsed: Double, duration: Double, omega: Double) -> CGFloat {
        guard duration > 0 else { return 1.0 }
        let t = max(0.0, min(duration, elapsed))
        if t >= duration { return 1.0 }
        let raw = 1.0 - (1.0 + omega * t) * exp(-omega * t)
        let norm = 1.0 - (1.0 + omega * duration) * exp(-omega * duration)
        return norm > 1e-6 ? CGFloat(min(1.0, max(0.0, raw / norm))) : CGFloat(t / duration)
    }
    static let findBarShowDuration: TimeInterval = 0.17
    static let findBarHideDuration: TimeInterval = 0.15
    static let addressPopoverOpenDuration: TimeInterval = 0.15
    static let activeHoverFaviconFadeInDuration: TimeInterval = 0.12
    static let tabOverviewOpenDuration: Double = 0.165  // matches Safari 27.3 `20_overview_enter` (~150-165 ms wall-clock)
    static let tabOverviewOpenBounce: Double = 0.0
    static let tabOverviewCloseDuration: Double = 0.180  // matches Safari 27.3 `21_overview_exit` (~158-180 ms wall-clock)
    static let tabOverviewCloseBounce: Double = 0.0

    // MARK: - Separate Tab Strip, Vertical Tab Rail, & Find Banner Exact Heights
    static let separateTabStripBarHeight: CGFloat = 38.0
    static let separateTabStripTrackHeight: CGFloat = 32.0
    static let separateTabStripHorizontalInset: CGFloat = 7.5
    static let verticalTabRailWidth: CGFloat = 52.0
    static let findBannerHeight: CGFloat = 43.0

    // MARK: - Vibrant Split Sidebar (`240 pt` wide, `0.5 pt` divider, `72×36` header capsule, `32 pt` rows)
    static let sidebarDefaultWidth: CGFloat = 240.0
    static let sidebarMinWidth: CGFloat = 200.0
    static let sidebarMaxWidth: CGFloat = 320.0
    static let sidebarHeaderCapsuleWidth: CGFloat = 72.0
    static let sidebarRowHeight: CGFloat = 32.0

    // MARK: - Top-Edge Sampling & Contrast Hysteresis
    static let topEdgeStripHeight: CGFloat = 3.0
    static let luminanceSwitchToLightInkThreshold: Double = 0.42
    static let luminanceSwitchToDarkInkThreshold: Double = 0.52
    static let topEdgeSampleDebounceInterval: TimeInterval = 0.045
    static let topEdgeTintAnimationDuration: TimeInterval = 0.22

    // MARK: - Subtle Refined HDR / EDR Lift for Active Tab Pill
    static func activeTabLinearExposure(for screen: NSScreen?) -> CGFloat {
        activeTabLinearExposure(headroom: screen?.maximumExtendedDynamicRangeColorComponentValue ?? 1.0)
    }

    static func activeTabLinearExposure(headroom rawHeadroom: CGFloat) -> CGFloat {
        let headroom = max(1.0, rawHeadroom)
        guard headroom > 1.02 else { return 1.0 }
        return min(1.07, 1.0 + 0.042 * min(headroom - 1.0, 1.6))
    }

    static func accentLinearExposure(for screen: NSScreen?) -> CGFloat {
        accentLinearExposure(headroom: screen?.maximumExtendedDynamicRangeColorComponentValue ?? 1.0)
    }

    static func accentLinearExposure(headroom rawHeadroom: CGFloat) -> CGFloat {
        let headroom = max(1.0, rawHeadroom)
        guard headroom > 1.02 else { return 1.0 }
        return min(1.10, 1.0 + 0.06 * min(headroom - 1.0, 1.5))
    }

    static func popoverTextLinearExposure(for screen: NSScreen?) -> CGFloat {
        popoverTextLinearExposure(headroom: screen?.maximumExtendedDynamicRangeColorComponentValue ?? 1.0)
    }

    static func popoverTextLinearExposure(headroom rawHeadroom: CGFloat) -> CGFloat {
        let headroom = max(1.0, rawHeadroom)
        guard headroom > 1.02 else { return 1.0 }
        return min(1.45, 1.0 + 0.27 * min(headroom - 1.0, 1.67))
    }
}
