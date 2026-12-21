import Foundation

enum ExtensionPopupSizes {
    private static let persistedSizesDefaultsKey = "Safarium.ExtensionPopupSizes.v1"

    static func cachedPopupSize(for extensionID: String) -> NSSize {
        guard let dict = UserDefaults.standard.dictionary(forKey: persistedSizesDefaultsKey) as? [String: [Double]],
              let pair = dict[extensionID.lowercased()],
              pair.count == 2,
              pair[0] >= 240, pair[1] >= 120 else {
            return NSSize(width: 380, height: 520)
        }
        return NSSize(width: round(min(600, pair[0])), height: round(min(600, pair[1])))
    }

    static func savePopupSize(_ size: NSSize, for extensionID: String) {
        var dict = (UserDefaults.standard.dictionary(forKey: persistedSizesDefaultsKey) as? [String: [Double]]) ?? [:]
        dict[extensionID.lowercased()] = [Double(round(size.width)), Double(round(size.height))]
        UserDefaults.standard.set(dict, forKey: persistedSizesDefaultsKey)
    }
}
