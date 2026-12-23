import Foundation

// The caller supplies UTF-8 buffers. A zero result indicates invalid arguments
// or insufficient output space. A negative result requests shell search resolution.
@_cdecl("safarium_normalize_url")
public func safariumNormalizeURL(
    _ input: UnsafePointer<CChar>?,
    _ output: UnsafeMutablePointer<CChar>?,
    _ capacity: Int32,
    _ engine: Int32 = 0
) -> Int32 {
    guard let input, let output, capacity > 0 else { return 0 }
    let raw = String(cString: input)
    guard let searchEngine = BrowserSearchEngine(rawValue: Int(engine)) else { return -1 }
    let result = URLInputNormalizer.normalize(raw) { searchEngine.searchURL(for: $0) }.absoluteString
    let bytes = result.utf8CString
    guard bytes.count <= Int(capacity) else { return 0 }
    for (index, byte) in bytes.enumerated() { output[index] = byte }
    return Int32(bytes.count - 1)
}

// Output contains the pinned, active and other tab widths in logical points.
@_cdecl("safarium_compact_tab_metrics")
public func safariumCompactTabMetrics(
    _ width: Double, _ total: Int32, _ pinned: Int32, _ active: Int32,
    _ output: UnsafeMutablePointer<Double>?
) -> Int32 {
    guard let output, width.isFinite, width >= 0, total > 0,
          pinned >= 0, pinned <= total, active == 0 || active == 1,
          active == 0 || pinned < total else { return 0 }
    let metrics = CompactTabMetrics.slotMetrics(
        trackWidth: CGFloat(width), totalSlots: Int(total),
        inactivePinnedCount: Int(pinned), hasVisibleActive: active != 0)
    output[0] = Double(metrics.pinnedW)
    output[1] = Double(metrics.activeW)
    output[2] = Double(metrics.eachOtherW)
    return 1
}

@_cdecl("safarium_compact_track_width")
public func safariumCompactTrackWidth(
    _ content: Double, _ available: Double, _ total: Int32, _ pinned: Int32,
    _ addressOnly: Int32, _ distractionControl: Int32
) -> Double {
    guard content.isFinite, available.isFinite, content >= 0, available >= 0,
          total > 0, pinned >= 0, pinned < total else { return -1 }
    return Double(CompactTabMetrics.trackWidth(
        contentWidth: CGFloat(content), availableWidth: CGFloat(available),
        totalSlots: Int(total), inactivePinnedCount: Int(pinned),
        addressOnly: addressOnly != 0, distractionControl: distractionControl != 0))
}
