import Foundation

/// Shared compact tab widths, in logical points.
enum CompactTabMetrics {
    static func slotMetrics(trackWidth w: CGFloat, totalSlots: Int, inactivePinnedCount: Int, hasVisibleActive: Bool)
        -> (pinnedW: CGFloat, activeW: CGFloat, eachOtherW: CGFloat) {
        let pinnedW: CGFloat = inactivePinnedCount > 0
            ? min(36.0, max(12.0, floor((w - 120.0) / CGFloat(inactivePinnedCount))))
            : 36.0
        let regularSlots = max(0, totalSlots - inactivePinnedCount)
        let regularInactiveCount = max(0, regularSlots - (hasVisibleActive ? 1 : 0))
        let pinnedGap: CGFloat = (inactivePinnedCount > 0 && regularSlots > 0) ? 4.0 : 0.0
        let interGaps: CGFloat = CGFloat(max(0, regularSlots - 1)) * 1.0
        let remainingW = max(0.0, w - CGFloat(inactivePinnedCount) * pinnedW - pinnedGap - interGaps)
        let equalW = regularSlots > 0 ? floor(remainingW / CGFloat(regularSlots)) : 0
        if hasVisibleActive && regularInactiveCount > 0 {
            let activeMin = activeMinimumWidth(trackWidth: w)
            let maxActiveAllowed = max(equalW, remainingW - 24.0 * CGFloat(regularInactiveCount))
            let activeW = min(maxActiveAllowed, max(equalW, activeMin))
            let eachOtherW = floor(max(0.0, remainingW - activeW) / CGFloat(regularInactiveCount))
            return (pinnedW, activeW, eachOtherW)
        }
        let activeW: CGFloat = hasVisibleActive ? equalW : 0
        let eachOtherW: CGFloat = regularInactiveCount > 0 ? equalW : 0
        return (pinnedW, activeW, eachOtherW)
    }

}

extension CompactTabMetrics {
    static func naturalTabWidth(contentWidth: CGFloat) -> CGFloat {
        max(280, (max(320, contentWidth) * (290.0 / 1200.0)).rounded())
    }

    static func activeMinimumWidth(trackWidth: CGFloat) -> CGFloat {
        guard trackWidth > 0 else { return 0 }
        return min(280, floor(trackWidth / 3))
    }

    static func addressWidth(contentWidth: CGFloat, availableWidth: CGFloat) -> CGFloat {
        let desired = max(280, min(540, (contentWidth * 0.365).rounded() + 40))
        return min(availableWidth, desired)
    }

    static func trackWidth(contentWidth: CGFloat, availableWidth: CGFloat, totalSlots: Int,
                           inactivePinnedCount: Int, addressOnly: Bool, distractionControl: Bool) -> CGFloat {
        if distractionControl { return min(availableWidth, 428) }
        if addressOnly { return addressWidth(contentWidth: contentWidth, availableWidth: availableWidth) }
        let pins = max(0, inactivePinnedCount)
        let regular = max(1, totalSlots - pins)
        let gaps = (pins > 0 ? 4 : 0) + max(0, regular - 1)
        return min(availableWidth, CGFloat(pins) * 36 + CGFloat(regular) * naturalTabWidth(contentWidth: contentWidth) + CGFloat(gaps))
    }
}
