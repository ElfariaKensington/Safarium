import Foundation

// The caller owns an empty per-import staging directory and frees the error.
@_cdecl("SafariumConvertWebExtension")
public func convertWebExtension(_ source: UnsafePointer<CChar>, _ identifier: UnsafePointer<CChar>,
                                _ root: UnsafePointer<CChar>, _ safari: Bool) -> UnsafeMutablePointer<CChar>? {
    let package = URL(fileURLWithPath: String(cString: source), isDirectory: true)
    let staging = URL(fileURLWithPath: String(cString: root), isDirectory: true)
    let converter = ExtensionCompatibilityConverter.shared
    if case .incompatible(let reason) = converter.analyze(manifestDir: package, fromSafariBundle: safari) {
        return strdup(reason)
    }
    do {
        _ = try converter.convertToChromiumMV3(sourceDir: package, extensionID: String(cString: identifier),
                                              stagingRootOverride: staging)
        return nil
    } catch {
        return strdup(error.localizedDescription)
    }
}

@_cdecl("SafariumExtensionPopupSize")
public func popupSize(_ identifier: UnsafePointer<CChar>, _ width: UnsafeMutablePointer<Int32>,
                      _ height: UnsafeMutablePointer<Int32>, _ save: Bool) {
    let id = String(cString: identifier)
    if save {
        ExtensionPopupSizes.savePopupSize(NSSize(width: Double(width.pointee), height: Double(height.pointee)), for: id)
    } else {
        let size = ExtensionPopupSizes.cachedPopupSize(for: id)
        width.pointee = Int32(size.width)
        height.pointee = Int32(size.height)
    }
}
