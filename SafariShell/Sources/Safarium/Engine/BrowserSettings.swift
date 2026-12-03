import AppKit
import CoreServices
import Foundation

extension Notification.Name {
    static let safariumSettingsDidChange = Notification.Name("SafariumSettingsDidChangeNotification")
    static let safariumWebsitePoliciesDidChange = Notification.Name("SafariumWebsitePoliciesDidChangeNotification")
}

/// Centralized, persistent, reactive settings store backing every pane of `SafariSettingsWindowController`,
/// Swift UI behavior (`SafariWindowController`, `CompactTabAddressBar`, `AddressBarPopoverView`, `AssetLoader`),
/// and Chromium `BrowserCore` preferences.
final class BrowserSettings {
    static let shared = BrowserSettings()

    private let defaults: UserDefaults

    // MARK: - Keys (shared with NSUserDefaults read by BrowserCore)

    enum Key {
        static let opensWith = "Safarium.Pref.OpensWith"
        static let newWindowOpensWith = "Safarium.Pref.NewWindowOpensWith"
        static let newTabOpensWith = "Safarium.Pref.NewTabOpensWith"
        static let homepage = "Safarium.Pref.Homepage"
        static let removeHistory = "Safarium.Pref.RemoveHistory"
        static let downloadLocation = "Safarium.Pref.DownloadLocation"
        static let customDownloadDir = "Safarium.Pref.CustomDownloadDir"
        static let removeDownloads = "Safarium.Pref.RemoveDownloads"
        static let openSafeFiles = "Safarium.Pref.OpenSafeFiles"
        static let useStockSafariAppIcon = "Safarium.Pref.UseStockSafariAppIcon"
        static let useSafariAppName = "Safarium.Pref.UseSafariAppName"

        static let openPagesInTabs = "Safarium.Pref.OpenPagesInTabs"
        static let autoCloseTabs = "Safarium.Pref.AutoCloseTabs"
        static let tabLayout = "Safarium.Pref.TabLayout"
        static let refractiveGlassToolbar = "Safarium.Pref.RefractiveGlassToolbar"
        static let refractiveGlassFrost = "Safarium.Pref.RefractiveGlassFrost"
        static let softEdgeToolbar = "Safarium.Pref.SoftEdgeToolbar"
        static let disableToolbarGlassHDR = "Safarium.Pref.DisableToolbarGlassHDR"
        static let alwaysShowTabTitles = "Safarium.Pref.AlwaysShowTabTitles"
        static let showFavoritesBar = "Safarium.Pref.ShowFavoritesBar"
        static let activateNewTabs = "Safarium.Pref.ActivateNewTabs"
        static let cmdNumberSwitch = "Safarium.Pref.CmdNumberSwitch"

        static let searchEngine = "Safarium.Pref.SearchEngine"
        static let samePrivateSearch = "Safarium.Pref.SamePrivateSearch"
        static let privateSearchEngine = "Safarium.Pref.PrivateSearchEngine"
        static let searchSuggestions = "Safarium.Pref.SearchSuggestions"
        static let quickWebsiteSearch = "Safarium.Pref.QuickWebsiteSearch"
        static let showFavoritesInSearch = "Safarium.Pref.ShowFavoritesInSearch"

        static let autofillPasswords = "Safarium.Pref.AutoFillPasswords"
        static let autofillAddresses = "Safarium.Pref.AutoFillAddresses"
        static let autofillCards = "Safarium.Pref.AutoFillCards"

        static let warnFraudulent = "Safarium.Pref.WarnFraudulent"
        static let enableJavaScript = "Safarium.Pref.EnableJavaScript"
        static let warnHTTP = "Safarium.Pref.WarnHTTP"
        static let httpsOnlyMode = "Safarium.Pref.HTTPSOnlyMode"

        static let preventTracking = "Safarium.Pref.PreventCrossSiteTracking"
        static let stripTrackingParams = "Safarium.Pref.StripTrackingParams"
        static let referrerTrimming = "Safarium.Pref.ReferrerTrimming"
        static let webrtcIPProtection = "Safarium.Pref.WebRTCIPProtection"
        static let privacyProtectionLevel = "Safarium.Pref.PrivacyProtectionLevel"
        static let touchIDLockedPrivate = "Safarium.Pref.TouchIDLockedPrivate"

        static let showFullAddress = "Safarium.Pref.ShowFullAddress"
        static let minFontEnabled = "Safarium.Pref.MinFontEnabled"
        static let minFontSize = "Safarium.Pref.MinFontSize"
        static let tabHighlightsAll = "Safarium.Pref.TabHighlightsAll"
        static let advancedFingerprint = "Safarium.Pref.AdvancedFingerprint"
        static let advancedFingerprintScope = "Safarium.Pref.AdvancedFingerprintScope"
        static let globalPrivacyControl = "Safarium.Pref.GlobalPrivacyControl"
        static let blockAllCookies = "Safarium.Pref.BlockAllCookies"
        static let customStyleSheet = "Safarium.Pref.CustomStyleSheet"
        static let customStyleSheetPath = "Safarium.Pref.CustomStyleSheetPath"
        static let defaultEncoding = "Safarium.Pref.DefaultEncoding"
        static let showDeveloperFeatures = "Safarium.Pref.ShowDeveloperFeatures"

        static let devAllowUnsigned = "Safarium.Pref.DevAllowUnsigned"
        static let devSeparateDevTools = "Safarium.Pref.DevSeparateDevTools"
        static let devDisableCache = "Safarium.Pref.DevDisableCache"
        static let remoteDebuggingEnabled = "Safarium.Pref.RemoteDebuggingEnabled"
        static let remoteDebuggingPort = "Safarium.Pref.RemoteDebuggingPort"
        static let inspectDiscoverNetworkTargets = "Safarium.Pref.InspectDiscoverNetworkTargets"
        static let inspectNetworkTargets = "Safarium.Pref.InspectNetworkTargets"

        static let savedSessionTabs = "Safarium.Session.SavedTabs.v1"
        static let savedSessionTabHistories = "Safarium.Session.SavedTabHistories.v1"
        static let savedSessionActiveIndex = "Safarium.Session.ActiveIndex.v1"
        static let savedSessionWindows = "Safarium.Session.Windows.v1"
        static let savedWindowFrame = "Safarium.Session.WindowFrame.v1"
        static let savedLastClosedWindowFrame = "Safarium.Session.LastClosedWindowFrame.v1"
        static let savedSettingsWindowTopLeft = "Safarium.Session.SettingsWindowTopLeft.v1"
        static let savedPrivacyReportWindowFrame = "Safarium.Session.PrivacyReportWindowFrame.v1"
    }

    struct SavedTabHistory: Codable, Equatable {
        var backURLs: [String]
        var forwardURLs: [String]
    }

    struct SavedWindowState: Codable, Equatable {
        var frame: String?
        var urls: [String]
        var activeIndex: Int
        var isSidebarOpen: Bool
        var tabHistories: [SavedTabHistory]? = nil
    }

    // MARK: - Search Engines

    enum SearchEngine: Int, CaseIterable {
        case google = 0
        case duckDuckGo = 1
        case bing = 2
        case yahoo = 3
        case ecosia = 4
        case perplexity = 5
        case kagi = 6

        var displayName: String {
            switch self {
            case .google: return "Google"
            case .duckDuckGo: return "DuckDuckGo"
            case .bing: return "Bing"
            case .yahoo: return "Yahoo"
            case .ecosia: return "Ecosia"
            case .perplexity: return "Perplexity"
            case .kagi: return "Kagi"
            }
        }

        func searchURL(for query: String) -> URL {
            var comps = URLComponents()
            comps.scheme = "https"
            switch self {
            case .google:
                comps.host = "www.google.com"
                comps.path = "/search"
                comps.queryItems = [URLQueryItem(name: "q", value: query)]
            case .duckDuckGo:
                comps.host = "duckduckgo.com"
                comps.path = "/"
                comps.queryItems = [URLQueryItem(name: "q", value: query)]
            case .bing:
                comps.host = "www.bing.com"
                comps.path = "/search"
                comps.queryItems = [URLQueryItem(name: "q", value: query)]
            case .yahoo:
                comps.host = "search.yahoo.com"
                comps.path = "/search"
                comps.queryItems = [URLQueryItem(name: "p", value: query)]
            case .ecosia:
                comps.host = "www.ecosia.org"
                comps.path = "/search"
                comps.queryItems = [URLQueryItem(name: "q", value: query)]
            case .perplexity:
                comps.host = "www.perplexity.ai"
                comps.path = "/search"
                comps.queryItems = [URLQueryItem(name: "q", value: query)]
            case .kagi:
                comps.host = "kagi.com"
                comps.path = "/search"
                comps.queryItems = [URLQueryItem(name: "q", value: query)]
            }
            // URLQueryItem leaves "+" raw, which servers decode as a space ("c++" -> "c  "): encode it explicitly.
            if let q = comps.percentEncodedQuery { comps.percentEncodedQuery = q.replacingOccurrences(of: "+", with: "%2B") }
            return comps.url ?? URL(string: "about:blank")!
        }

        func suggestURL(for query: String) -> URL? {
            var comps = URLComponents()
            comps.scheme = "https"
            switch self {
            case .google, .perplexity, .kagi:
                comps.host = "suggestqueries.google.com"
                comps.path = "/complete/search"
                comps.queryItems = [
                    URLQueryItem(name: "client", value: "firefox"),
                    URLQueryItem(name: "q", value: query)
                ]
            case .duckDuckGo:
                comps.host = "duckduckgo.com"
                comps.path = "/ac/"
                comps.queryItems = [
                    URLQueryItem(name: "q", value: query),
                    URLQueryItem(name: "type", value: "list")
                ]
            case .bing:
                comps.host = "api.bing.com"
                comps.path = "/osjson.aspx"
                comps.queryItems = [URLQueryItem(name: "query", value: query)]
            case .yahoo:
                comps.host = "search.yahoo.com"
                comps.path = "/sugg/ff"
                comps.queryItems = [
                    URLQueryItem(name: "output", value: "fxjson"),
                    URLQueryItem(name: "command", value: query)
                ]
            case .ecosia:
                comps.host = "ac.ecosia.org"
                comps.path = "/autocomplete"
                comps.queryItems = [
                    URLQueryItem(name: "q", value: query),
                    URLQueryItem(name: "type", value: "list")
                ]
            }
            return comps.url
        }
    }

    static let minFontSizes: [Int] = [9, 10, 11, 12, 14, 16, 18, 24]
    static let encodingNames: [String] = [
        "UTF-8",
        "ISO-8859-1",
        "windows-1252",
        "ISO-8859-2",
        "Shift_JIS"
    ]
    static let pageZoomValues: [Double] = [0.50, 0.75, 0.85, 1.0, 1.15, 1.25, 1.50, 1.75, 2.0, 2.5, 3.0]

    private static let safeFileExtensions: Set<String> = [
        "pdf", "png", "jpg", "jpeg", "gif", "webp", "heic", "tiff", "bmp", "svg",
        "mp4", "mov", "m4v", "webm", "mp3", "m4a", "wav", "aac", "flac",
        "txt", "rtf", "md", "csv", "zip", "gz", "tar"
    ]

    init(defaults: UserDefaults = .standard) {
        self.defaults = defaults
    }

    // MARK: - Generic Typed Accessors

    func bool(_ key: String, default defaultValue: Bool) -> Bool {
        guard defaults.object(forKey: key) != nil else { return defaultValue }
        return defaults.bool(forKey: key)
    }

    func int(_ key: String, default defaultValue: Int) -> Int {
        guard defaults.object(forKey: key) != nil else { return defaultValue }
        return defaults.integer(forKey: key)
    }

    func string(_ key: String, default defaultValue: String = "") -> String {
        defaults.string(forKey: key) ?? defaultValue
    }

    func set(_ value: Any?, forKey key: String) {
        defaults.set(value, forKey: key)
        notifyChanged(key: key)
    }

    func notifyChanged(key: String) {
        NotificationCenter.default.post(
            name: .safariumSettingsDidChange,
            object: self,
            userInfo: ["key": key]
        )
    }

    // MARK: - General

    /// 0 = All windows from last session, 1 = All non-private windows from last session, 2 = A new window, 3 = A new private window
    var opensWithIndex: Int { int(Key.opensWith, default: 0) }
    /// 0 = Start Page, 1 = Homepage, 2 = Empty Page, 3 = Same Page
    var newWindowOpensWithIndex: Int { int(Key.newWindowOpensWith, default: 0) }
    var newTabOpensWithIndex: Int { int(Key.newTabOpensWith, default: 0) }

    var homepageURL: URL? {
        let raw = string(Key.homepage).trimmingCharacters(in: .whitespacesAndNewlines)
        guard !raw.isEmpty else { return nil }
        if raw.contains("://") {
            return URL(string: raw)
        }
        return URL(string: "https://\(raw)")
    }

    func resolvedNewTabURL(activeTabURL: URL?) -> URL {
        switch newTabOpensWithIndex {
        case 1:
            return homepageURL ?? URL(string: "safarium://start")!
        case 2:
            return URL(string: "about:blank")!
        case 3:
            if let active = activeTabURL, active.isWebURL {
                return active
            }
            return URL(string: "safarium://start")!
        default:
            return URL(string: "safarium://start")!
        }
    }

    func resolvedNewWindowURL(activeTabURL: URL?) -> URL {
        switch newWindowOpensWithIndex {
        case 1:
            return homepageURL ?? URL(string: "safarium://start")!
        case 2:
            return URL(string: "about:blank")!
        case 3:
            if let active = activeTabURL, active.isWebURL {
                return active
            }
            return URL(string: "safarium://start")!
        default:
            return URL(string: "safarium://start")!
        }
    }

    var historyRetentionSeconds: TimeInterval? {
        switch int(Key.removeHistory, default: 4) {
        case 0: return 86_400
        case 1: return 86_400 * 7
        case 2: return 86_400 * 14
        case 3: return 86_400 * 30
        case 4: return 86_400 * 365
        default: return nil
        }
    }

    /// 0 = Downloads, 1 = Desktop, 2 = Ask for each download, 3 = Custom folder
    var downloadLocationMode: Int { int(Key.downloadLocation, default: 0) }

    var resolvedDownloadDirectoryPath: String {
        switch downloadLocationMode {
        case 1:
            return NSSearchPathForDirectoriesInDomains(.desktopDirectory, .userDomainMask, true).first
                ?? (NSHomeDirectory() as NSString).appendingPathComponent("Desktop")
        case 3:
            let custom = string(Key.customDownloadDir)
            if !custom.isEmpty { return custom }
            fallthrough
        default:
            return NSSearchPathForDirectoriesInDomains(.downloadsDirectory, .userDomainMask, true).first
                ?? (NSHomeDirectory() as NSString).appendingPathComponent("Downloads")
        }
    }

    var askForEachDownload: Bool { downloadLocationMode == 2 }
    var removeDownloadsMode: Int { int(Key.removeDownloads, default: 0) }
    var openSafeFilesAfterDownloading: Bool { bool(Key.openSafeFiles, default: false) }

    func isSafeDownloadFile(atPath path: String) -> Bool {
        let ext = URL(fileURLWithPath: path).pathExtension.lowercased()
        return Self.safeFileExtensions.contains(ext)
    }

    func isDefaultBrowser() -> Bool {
        var comps = URLComponents()
        comps.scheme = "https"
        comps.host = "example.com"
        guard let testURL = comps.url,
              let handlerURL = NSWorkspace.shared.urlForApplication(toOpen: testURL),
              let myBundleID = Bundle.main.bundleIdentifier,
              let handlerBundle = Bundle(url: handlerURL) else {
            return false
        }
        return handlerBundle.bundleIdentifier == myBundleID
    }

    func setAsDefaultBrowser(completion: @escaping (Bool, Error?) -> Void) {
        let appURL = Bundle.main.bundleURL
        guard appURL.pathExtension == "app" else {
            completion(false, nil)
            return
        }
        // Ensure LaunchServices has indexed this bundle's http/https CFBundleURLTypes before requesting default status.
        LSRegisterURL(appURL as CFURL, true)
        NSWorkspace.shared.setDefaultApplication(at: appURL, toOpenURLsWithScheme: "http") { [weak self] err1 in
            if let err1 {
                DispatchQueue.main.async {
                    completion(false, err1)
                }
                return
            }
            // On macOS, accepting the "http" default web browser prompt normally switches both http and https.
            // Only invoke the https handler update if https is not yet routed to this app.
            if self?.isDefaultBrowser() == true {
                DispatchQueue.main.async {
                    completion(true, nil)
                }
                return
            }
            NSWorkspace.shared.setDefaultApplication(at: appURL, toOpenURLsWithScheme: "https") { [weak self] err2 in
                DispatchQueue.main.async {
                    let isNowDefault = (err2 == nil) && (self?.isDefaultBrowser() ?? true)
                    completion(isNowDefault, err2)
                }
            }
        }
    }

    func saveSession(urls: [String], activeIndex: Int, tabHistories: [SavedTabHistory]? = nil) {
        var filtered: [String] = []
        var filteredHistories: [SavedTabHistory] = []
        for (i, u) in urls.enumerated() where !u.isEmpty {
            filtered.append(u)
            if let histories = tabHistories, i < histories.count {
                filteredHistories.append(histories[i])
            } else {
                filteredHistories.append(SavedTabHistory(backURLs: [], forwardURLs: []))
            }
        }
        // Remap the active index through the empty-URL filter so it still points at the same tab.
        let preceding = urls.prefix(max(0, min(activeIndex, urls.count))).filter { !$0.isEmpty }.count
        defaults.set(filtered, forKey: Key.savedSessionTabs)
        defaults.set(max(0, min(max(0, filtered.count - 1), preceding)), forKey: Key.savedSessionActiveIndex)
        if let data = try? JSONEncoder().encode(filteredHistories) {
            defaults.set(data, forKey: Key.savedSessionTabHistories)
        }
    }

    func savedSessionTabHistories() -> [SavedTabHistory] {
        guard let data = defaults.data(forKey: Key.savedSessionTabHistories),
              let decoded = try? JSONDecoder().decode([SavedTabHistory].self, from: data) else {
            return []
        }
        return decoded
    }

    func savedSession() -> (urls: [URL], activeIndex: Int) {
        let raw = defaults.stringArray(forKey: Key.savedSessionTabs) ?? []
        let urls = raw.compactMap { URL(string: $0) }
        let storedIdx = max(0, defaults.integer(forKey: Key.savedSessionActiveIndex))
        // Remap through any malformed entries dropped by compactMap so the active tab stays the same.
        let idx = raw.prefix(min(storedIdx, raw.count)).filter { URL(string: $0) != nil }.count
        return (urls, max(0, min(max(0, urls.count - 1), idx)))
    }

    func clampWindowFrame(
        _ parsed: NSRect,
        minSize: NSSize = NSSize(width: SafariMetrics.minWindowWidth, height: SafariMetrics.minWindowHeight),
        screens: [NSScreen] = NSScreen.screens
    ) -> NSRect? {
        guard parsed.origin.x.isFinite, parsed.origin.y.isFinite,
              parsed.width.isFinite, parsed.height.isFinite,
              parsed.width >= minSize.width - 0.5,
              parsed.height >= minSize.height - 0.5 else { return nil }

        let visibleFrames = screens.map(\.visibleFrame).filter { $0.width > 0 && $0.height > 0 }
        let targetVisible: NSRect? = visibleFrames.max { a, b in
            let ia = a.intersection(parsed)
            let ib = b.intersection(parsed)
            let areaA = ia.isNull ? 0 : ia.width * ia.height
            let areaB = ib.isNull ? 0 : ib.width * ib.height
            return areaA < areaB
        }.flatMap { best in
            let inter = best.intersection(parsed)
            if !inter.isNull && inter.width * inter.height > 0 { return best }
            return NSScreen.main?.visibleFrame ?? visibleFrames.first
        } ?? NSScreen.main?.visibleFrame

        guard let visible = targetVisible, visible.width > 0, visible.height > 0 else { return parsed }
        let w = min(max(parsed.width, minSize.width), visible.width)
        let h = min(max(parsed.height, minSize.height), visible.height)
        let x = min(max(parsed.origin.x, visible.minX), max(visible.minX, visible.maxX - w))
        let y = min(max(parsed.origin.y, visible.minY), max(visible.minY, visible.maxY - h))
        return NSRect(x: round(x), y: round(y), width: round(w), height: round(h))
    }

    func saveWindowSession(_ windows: [SavedWindowState], updatePrimaryFrame: Bool = true) {
        let sanitized: [SavedWindowState] = windows.compactMap { win in
            var filtered: [String] = []
            var filteredHistories: [SavedTabHistory] = []
            for (i, u) in win.urls.enumerated() where !u.isEmpty {
                filtered.append(u)
                if let histories = win.tabHistories, i < histories.count {
                    filteredHistories.append(histories[i])
                } else {
                    filteredHistories.append(SavedTabHistory(backURLs: [], forwardURLs: []))
                }
            }
            guard !filtered.isEmpty else { return nil }
            let preceding = win.urls.prefix(max(0, min(win.activeIndex, win.urls.count))).filter { !$0.isEmpty }.count
            let clampedIdx = max(0, min(max(0, filtered.count - 1), preceding))
            return SavedWindowState(
                frame: win.frame,
                urls: filtered,
                activeIndex: clampedIdx,
                isSidebarOpen: win.isSidebarOpen,
                tabHistories: filteredHistories
            )
        }
        guard !sanitized.isEmpty else { return }
        if let data = try? JSONEncoder().encode(sanitized) {
            defaults.set(data, forKey: Key.savedSessionWindows)
        }
        // Keep single-window legacy keys synced with the frontmost (last) saved window.
        if let primary = sanitized.last {
            saveSession(urls: primary.urls, activeIndex: primary.activeIndex, tabHistories: primary.tabHistories)
            if updatePrimaryFrame, let frameStr = primary.frame {
                saveWindowFrame(NSRectFromString(frameStr))
            }
        }
    }

    func savedWindowSession(
        screens: [NSScreen] = NSScreen.screens
    ) -> [(frame: NSRect?, urls: [URL], activeIndex: Int, isSidebarOpen: Bool)] {
        if let data = defaults.data(forKey: Key.savedSessionWindows),
           let decoded = try? JSONDecoder().decode([SavedWindowState].self, from: data) {
            let restored: [(frame: NSRect?, urls: [URL], activeIndex: Int, isSidebarOpen: Bool)] = decoded.compactMap { win in
                let urls = win.urls.compactMap { URL(string: $0) }
                guard !urls.isEmpty else { return nil }
                let storedIdx = max(0, win.activeIndex)
                let idx = win.urls.prefix(min(storedIdx, win.urls.count)).filter { URL(string: $0) != nil }.count
                let clampedIdx = max(0, min(max(0, urls.count - 1), idx))
                let frame = win.frame.flatMap { clampWindowFrame(NSRectFromString($0), screens: screens) }
                return (frame: frame, urls: urls, activeIndex: clampedIdx, isSidebarOpen: win.isSidebarOpen)
            }
            if !restored.isEmpty {
                return restored
            }
        }
        let legacy = savedSession()
        guard !legacy.urls.isEmpty else { return [] }
        return [(frame: savedWindowFrame(screens: screens), urls: legacy.urls, activeIndex: legacy.activeIndex, isSidebarOpen: false)]
    }

    func savedWindowSessionWithHistory(
        screens: [NSScreen] = NSScreen.screens
    ) -> [(frame: NSRect?, urls: [URL], activeIndex: Int, isSidebarOpen: Bool, tabHistories: [SavedTabHistory])] {
        if let data = defaults.data(forKey: Key.savedSessionWindows),
           let decoded = try? JSONDecoder().decode([SavedWindowState].self, from: data) {
            let restored: [(frame: NSRect?, urls: [URL], activeIndex: Int, isSidebarOpen: Bool, tabHistories: [SavedTabHistory])] = decoded.compactMap { win in
                var urls: [URL] = []
                var histories: [SavedTabHistory] = []
                for (i, raw) in win.urls.enumerated() {
                    guard let u = URL(string: raw) else { continue }
                    urls.append(u)
                    if let h = win.tabHistories, i < h.count {
                        histories.append(h[i])
                    } else {
                        histories.append(SavedTabHistory(backURLs: [], forwardURLs: []))
                    }
                }
                guard !urls.isEmpty else { return nil }
                let storedIdx = max(0, win.activeIndex)
                let idx = win.urls.prefix(min(storedIdx, win.urls.count)).filter { URL(string: $0) != nil }.count
                let clampedIdx = max(0, min(max(0, urls.count - 1), idx))
                let frame = win.frame.flatMap { clampWindowFrame(NSRectFromString($0), screens: screens) }
                return (frame: frame, urls: urls, activeIndex: clampedIdx, isSidebarOpen: win.isSidebarOpen, tabHistories: histories)
            }
            if !restored.isEmpty {
                return restored
            }
        }
        let legacy = savedSession()
        guard !legacy.urls.isEmpty else { return [] }
        let legacyHistories = savedSessionTabHistories()
        let padded = legacy.urls.indices.map { i in
            i < legacyHistories.count ? legacyHistories[i] : SavedTabHistory(backURLs: [], forwardURLs: [])
        }
        return [(frame: savedWindowFrame(screens: screens), urls: legacy.urls, activeIndex: legacy.activeIndex, isSidebarOpen: false, tabHistories: padded)]
    }

    func saveWindowFrame(_ frame: NSRect) {
        guard frame.origin.x.isFinite, frame.origin.y.isFinite,
              frame.width.isFinite, frame.height.isFinite,
              frame.width >= SafariMetrics.minWindowWidth - 0.5,
              frame.height >= SafariMetrics.minWindowHeight - 0.5 else { return }
        defaults.set(NSStringFromRect(frame), forKey: Key.savedWindowFrame)
    }

    func savedWindowFrame(screens: [NSScreen] = NSScreen.screens) -> NSRect? {
        guard let raw = defaults.string(forKey: Key.savedWindowFrame), !raw.isEmpty else { return nil }
        return clampWindowFrame(NSRectFromString(raw), screens: screens)
    }

    func saveLastClosedWindowFrame(_ frame: NSRect) {
        guard frame.origin.x.isFinite, frame.origin.y.isFinite,
              frame.width.isFinite, frame.height.isFinite,
              frame.width >= SafariMetrics.minWindowWidth - 0.5,
              frame.height >= SafariMetrics.minWindowHeight - 0.5 else { return }
        defaults.set(NSStringFromRect(frame), forKey: Key.savedLastClosedWindowFrame)
    }

    func savedLastClosedWindowFrame(screens: [NSScreen] = NSScreen.screens) -> NSRect? {
        guard let raw = defaults.string(forKey: Key.savedLastClosedWindowFrame), !raw.isEmpty else { return nil }
        return clampWindowFrame(NSRectFromString(raw), screens: screens)
    }

    func savePrivacyReportWindowFrame(_ frame: NSRect) {
        guard frame.origin.x.isFinite, frame.origin.y.isFinite,
              frame.width.isFinite, frame.height.isFinite,
              frame.width >= 680 - 0.5,
              frame.height >= 460 - 0.5 else { return }
        defaults.set(NSStringFromRect(frame), forKey: Key.savedPrivacyReportWindowFrame)
    }

    func savedPrivacyReportWindowFrame(screens: [NSScreen] = NSScreen.screens) -> NSRect? {
        guard let raw = defaults.string(forKey: Key.savedPrivacyReportWindowFrame), !raw.isEmpty else { return nil }
        return clampWindowFrame(NSRectFromString(raw), minSize: NSSize(width: 680, height: 460), screens: screens)
    }

    func clearSavedWindowSession() {
        defaults.removeObject(forKey: Key.savedSessionWindows)
        defaults.removeObject(forKey: Key.savedSessionTabHistories)
    }

    func flushToDisk() {
        defaults.synchronize()
    }

    func saveSettingsWindowTopLeft(_ topLeft: NSPoint) {
        guard topLeft.x.isFinite, topLeft.y.isFinite else { return }
        defaults.set(NSStringFromPoint(topLeft), forKey: Key.savedSettingsWindowTopLeft)
    }

    func savedSettingsWindowTopLeft(for windowSize: NSSize, screens: [NSScreen] = NSScreen.screens) -> NSPoint? {
        guard let raw = defaults.string(forKey: Key.savedSettingsWindowTopLeft), !raw.isEmpty else { return nil }
        let parsed = NSPointFromString(raw)
        guard parsed.x.isFinite, parsed.y.isFinite else { return nil }
        let candidate = NSRect(x: parsed.x, y: parsed.y - windowSize.height, width: windowSize.width, height: windowSize.height)
        let visibleFrames = screens.map(\.visibleFrame).filter { $0.width > 0 && $0.height > 0 }
        let targetVisible: NSRect? = visibleFrames.max { a, b in
            let ia = a.intersection(candidate)
            let ib = b.intersection(candidate)
            let areaA = ia.isNull ? 0 : ia.width * ia.height
            let areaB = ib.isNull ? 0 : ib.width * ib.height
            return areaA < areaB
        }.flatMap { best in
            let inter = best.intersection(candidate)
            if !inter.isNull && inter.width * inter.height > 0 { return best }
            return NSScreen.main?.visibleFrame ?? visibleFrames.first
        } ?? NSScreen.main?.visibleFrame

        guard let visible = targetVisible, visible.width > 0, visible.height > 0 else { return parsed }
        let x = min(max(parsed.x, visible.minX), max(visible.minX, visible.maxX - windowSize.width))
        let minTopY = min(visible.maxY, visible.minY + windowSize.height)
        let topY = min(max(parsed.y, minTopY), visible.maxY)
        return NSPoint(x: round(x), y: round(topY))
    }

    // MARK: - Tabs

    var openPagesInTabsMode: Int { int(Key.openPagesInTabs, default: 0) }
    /// 0 = Manually, 1 = After one day, 2 = After one week, 3 = After one month
    var autoCloseTabInterval: TimeInterval? {
        switch int(Key.autoCloseTabs, default: 0) {
        case 1: return 86_400
        case 2: return 86_400 * 7
        case 3: return 86_400 * 30
        default: return nil
        }
    }
    var tabLayout: String { string(Key.tabLayout, default: "compact") }
    /// View > Show Favorites Bar (⇧⌘B).
    var showFavoritesBar: Bool {
        get { bool(Key.showFavoritesBar, default: false) }
        set { set(newValue, forKey: Key.showFavoritesBar) }
    }
    var refractiveGlassToolbar: Bool {
        get { bool(Key.refractiveGlassToolbar, default: false) }
        set { set(newValue, forKey: Key.refractiveGlassToolbar) }
    }
    /// "Soft Edge" toolbar: the Default frost fading out inside the toolbar band (scrolled content shows softly
    /// at its bottom edge). Never extends below the toolbar; ignored while Liquid Glass is on.
    var softEdgeToolbar: Bool {
        get { bool(Key.softEdgeToolbar, default: false) }
        set { set(newValue, forKey: Key.softEdgeToolbar) }
    }
    var isSoftEdgeToolbarActive: Bool { softEdgeToolbar && !refractiveGlassToolbar }
    var refractiveGlassFrost: Double {
        get {
            guard defaults.object(forKey: Key.refractiveGlassFrost) != nil else { return 0.0 }
            return max(0.0, min(24.0, defaults.double(forKey: Key.refractiveGlassFrost)))
        }
        set {
            let clamped = max(0.0, min(24.0, newValue))
            defaults.set(clamped, forKey: Key.refractiveGlassFrost)
            NotificationCenter.default.post(
                name: .safariumSettingsDidChange,
                object: self,
                userInfo: ["key": Key.refractiveGlassFrost]
            )
        }
    }
    var disableToolbarGlassHDR: Bool {
        get { bool(Key.disableToolbarGlassHDR, default: false) }
        set { set(newValue, forKey: Key.disableToolbarGlassHDR) }
    }
    /// Use macOS's built-in Safari app icon from `/Applications/Safari.app` instead of Safarium's custom icon.
    var useStockSafariAppIcon: Bool {
        get { bool(Key.useStockSafariAppIcon, default: false) }
        set { set(newValue, forKey: Key.useStockSafariAppIcon) }
    }
    /// Display "Safari" instead of "Safarium" in the application menu and process display name.
    var useSafariAppName: Bool {
        get { bool(Key.useSafariAppName, default: false) }
        set { set(newValue, forKey: Key.useSafariAppName) }
    }
    var effectiveAppDisplayName: String {
        useSafariAppName ? "Safari" : "Safarium"
    }
    /// True when Liquid Glass toolbar mode is active and HDR/EDR is disabled for toolbar glass surfaces.
    var isToolbarGlassHDRDisabled: Bool {
        refractiveGlassToolbar && disableToolbarGlassHDR
    }
    var alwaysShowWebsiteTitles: Bool { bool(Key.alwaysShowTabTitles, default: false) }
    var activateNewTabsOnOpen: Bool { bool(Key.activateNewTabs, default: false) }
    var cmdNumberSwitchesTabs: Bool { bool(Key.cmdNumberSwitch, default: true) }

    // MARK: - Quick Website Search

    struct QuickSearchSite: Codable, Equatable {
        var keyword: String
        var domain: String
        var templateURL: String // contains "%@" placeholder
    }

    static let defaultQuickSearchSites: [QuickSearchSite] = [
        .init(keyword: "youtube", domain: "youtube.com", templateURL: "https://www.youtube.com/results?search_query=%@"),
        .init(keyword: "github", domain: "github.com", templateURL: "https://github.com/search?q=%@"),
        .init(keyword: "wikipedia", domain: "wikipedia.org", templateURL: "https://en.wikipedia.org/w/index.php?search=%@"),
        .init(keyword: "reddit", domain: "reddit.com", templateURL: "https://www.reddit.com/search/?q=%@"),
        .init(keyword: "amazon", domain: "amazon.com", templateURL: "https://www.amazon.com/s?k=%@")
    ]

    private static let quickSearchDefaultsKey = "Safarium.QuickSearchSites.v1"

    func quickSearchSites() -> [QuickSearchSite] {
        if let data = defaults.data(forKey: Self.quickSearchDefaultsKey),
           let decoded = try? JSONDecoder().decode([QuickSearchSite].self, from: data) {
            return decoded
        }
        return Self.defaultQuickSearchSites
    }

    func saveQuickSearchSites(_ sites: [QuickSearchSite]) {
        if let data = try? JSONEncoder().encode(sites) {
            defaults.set(data, forKey: Self.quickSearchDefaultsKey)
            notifyChanged(key: Key.quickWebsiteSearch)
        }
    }

    func matchQuickWebsiteSearch(for rawInput: String) -> (site: QuickSearchSite, query: String, url: URL)? {
        guard enableQuickWebsiteSearch else { return nil }
        let trimmed = rawInput.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let spaceIdx = trimmed.firstIndex(where: { $0.isWhitespace }) else { return nil }
        let prefix = String(trimmed[..<spaceIdx]).lowercased()
        let rest = String(trimmed[trimmed.index(after: spaceIdx)...]).trimmingCharacters(in: .whitespacesAndNewlines)
        guard !prefix.isEmpty, !rest.isEmpty else { return nil }

        let sites = quickSearchSites()
        guard let matched = sites.first(where: {
            $0.keyword.lowercased() == prefix || $0.domain.lowercased() == prefix
        }) else { return nil }

        var queryValueAllowed = CharacterSet.urlQueryAllowed
        queryValueAllowed.remove(charactersIn: "&=+#;")
        let encoded = rest.addingPercentEncoding(withAllowedCharacters: queryValueAllowed) ?? rest
        let urlStr = matched.templateURL.replacingOccurrences(of: "%@", with: encoded)
        guard let url = URL(string: urlStr) else { return nil }
        return (matched, rest, url)
    }

    // MARK: - Search

    var primarySearchEngine: SearchEngine {
        SearchEngine(rawValue: int(Key.searchEngine, default: 0)) ?? .google
    }

    var samePrivateSearchEngine: Bool { bool(Key.samePrivateSearch, default: true) }

    var privateSearchEngine: SearchEngine {
        SearchEngine(rawValue: int(Key.privateSearchEngine, default: 1)) ?? .duckDuckGo
    }

    func effectiveSearchEngine(isPrivate: Bool) -> SearchEngine {
        (isPrivate && !samePrivateSearchEngine) ? privateSearchEngine : primarySearchEngine
    }

    var includeSearchSuggestions: Bool { bool(Key.searchSuggestions, default: true) }
    var enableQuickWebsiteSearch: Bool { bool(Key.quickWebsiteSearch, default: true) }
    var showFavoritesInSearch: Bool { bool(Key.showFavoritesInSearch, default: true) }

    // MARK: - Security & Privacy

    var warnFraudulentWebsites: Bool { bool(Key.warnFraudulent, default: true) }
    var enableJavaScript: Bool { bool(Key.enableJavaScript, default: true) }
    var warnBeforeHTTP: Bool { bool(Key.warnHTTP, default: false) }
    var httpsOnlyMode: Bool { bool(Key.httpsOnlyMode, default: true) }
    var preventCrossSiteTracking: Bool { bool(Key.preventTracking, default: true) }
    var stripTrackingParams: Bool { bool(Key.stripTrackingParams, default: true) }
    var referrerTrimming: Bool { bool(Key.referrerTrimming, default: true) }
    var webrtcIPProtection: Bool { bool(Key.webrtcIPProtection, default: true) }
    var privacyProtectionLevel: PrivacyProtectionLevel {
        PrivacyProtectionLevel(rawValue: int(Key.privacyProtectionLevel, default: 0)) ?? .standard
    }
    var requireTouchIDForPrivate: Bool { bool(Key.touchIDLockedPrivate, default: true) }

    // MARK: - Advanced & Developer

    var showFullWebsiteAddress: Bool { bool(Key.showFullAddress, default: false) }
    var minFontEnabled: Bool { bool(Key.minFontEnabled, default: false) }
    var effectiveMinimumFontSize: Int {
        guard minFontEnabled else { return 0 }
        let idx = max(0, min(Self.minFontSizes.count - 1, int(Key.minFontSize, default: 0)))
        return Self.minFontSizes[idx]
    }
    var tabHighlightsAll: Bool { bool(Key.tabHighlightsAll, default: false) }
    var advancedFingerprintProtection: Bool { bool(Key.advancedFingerprint, default: true) }
    var advancedFingerprintScope: Int { int(Key.advancedFingerprintScope, default: 1) }
    var globalPrivacyControl: Bool { bool(Key.globalPrivacyControl, default: false) }
    var blockAllCookies: Bool { bool(Key.blockAllCookies, default: false) }
    var customStyleSheetPath: String {
        guard int(Key.customStyleSheet, default: 0) == 1 else { return "" }
        return string(Key.customStyleSheetPath)
    }
    var defaultEncodingCharset: String {
        let idx = max(0, min(Self.encodingNames.count - 1, int(Key.defaultEncoding, default: 0)))
        return Self.encodingNames[idx]
    }
    var showDeveloperFeatures: Bool { bool(Key.showDeveloperFeatures, default: true) }
    var devAllowUnsignedExtensions: Bool { bool(Key.devAllowUnsigned, default: true) }
    var devSeparateDevToolsWindow: Bool { bool(Key.devSeparateDevTools, default: false) }
    var devDisableCache: Bool { bool(Key.devDisableCache, default: false) }

    /// Disabled by default in production; users must explicitly opt in via `safarium://inspect/#remote-debugging`.
    var remoteDebuggingEnabled: Bool {
        get { bool(Key.remoteDebuggingEnabled, default: false) }
        set { set(newValue, forKey: Key.remoteDebuggingEnabled) }
    }

    static let defaultRemoteDebuggingPort: Int = 9222

    var remoteDebuggingPort: Int {
        get {
            let stored = int(Key.remoteDebuggingPort, default: Self.defaultRemoteDebuggingPort)
            return (1024...65535).contains(stored) ? stored : Self.defaultRemoteDebuggingPort
        }
        set {
            let clamped = (1024...65535).contains(newValue) ? newValue : Self.defaultRemoteDebuggingPort
            set(clamped, forKey: Key.remoteDebuggingPort)
        }
    }

    var inspectDiscoverNetworkTargets: Bool {
        get { bool(Key.inspectDiscoverNetworkTargets, default: true) }
        set { set(newValue, forKey: Key.inspectDiscoverNetworkTargets) }
    }

    static let defaultInspectNetworkTargets: [String] = ["localhost:9222", "localhost:9229"]

    var inspectNetworkTargets: [String] {
        get {
            if let arr = defaults.stringArray(forKey: Key.inspectNetworkTargets) {
                return arr
            }
            return Self.defaultInspectNetworkTargets
        }
        set {
            let cleaned = newValue
                .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
                .filter { !$0.isEmpty }
            var deduped: [String] = []
            for item in cleaned where !deduped.contains(where: { $0.caseInsensitiveCompare(item) == .orderedSame }) {
                deduped.append(item)
            }
            defaults.set(deduped, forKey: Key.inspectNetworkTargets)
            NotificationCenter.default.post(
                name: .safariumSettingsDidChange,
                object: self,
                userInfo: ["key": Key.inspectNetworkTargets]
            )
        }
    }

    // MARK: - Websites Per-Host Policies

    static func normalizedHost(from url: URL?) -> String? {
        guard let host = url?.host?.lowercased(), !host.isEmpty else { return nil }
        return host.hasPrefix("www.") ? String(host.dropFirst(4)) : host
    }

    func setWebsitePolicy(category: String, host: String, index: Int) {
        defaults.set(index, forKey: "Safarium.SitePolicy.\(category).\(host)")
        NotificationCenter.default.post(
            name: .safariumWebsitePoliciesDidChange,
            object: self,
            userInfo: ["category": category, "host": host, "index": index]
        )
    }

    func setWebsiteDefaultPolicy(category: String, index: Int) {
        defaults.set(index, forKey: "Safarium.SiteDefault.\(category)")
        NotificationCenter.default.post(
            name: .safariumWebsitePoliciesDidChange,
            object: self,
            userInfo: ["category": category, "index": index]
        )
    }

    func websitePolicyIndex(category: String, host: String?, defaultIndex: Int) -> Int {
        if let host, !host.isEmpty {
            let hostKey = "Safarium.SitePolicy.\(category).\(host)"
            if defaults.object(forKey: hostKey) != nil {
                return defaults.integer(forKey: hostKey)
            }
        }
        let globalKey = "Safarium.SiteDefault.\(category)"
        if defaults.object(forKey: globalKey) != nil {
            return defaults.integer(forKey: globalKey)
        }
        return defaultIndex
    }

    func configuredHosts(for category: String) -> [String] {
        let prefix = "Safarium.SitePolicy.\(category)."
        return defaults.dictionaryRepresentation().keys
            .filter { $0.hasPrefix(prefix) }
            .map { String($0.dropFirst(prefix.count)) }
            .sorted()
    }

    func removeWebsitePolicy(category: String, host: String) {
        defaults.removeObject(forKey: "Safarium.SitePolicy.\(category).\(host)")
        NotificationCenter.default.post(
            name: .safariumWebsitePoliciesDidChange,
            object: self,
            userInfo: ["category": category, "host": host]
        )
    }

    func websiteDefaultPolicyIndex(category: String, defaultIndex: Int) -> Int {
        websitePolicyIndex(category: category, host: nil, defaultIndex: defaultIndex)
    }

    /// Canonical Content Blockers helper (`0 = On`, `1 = Off`).
    func isContentBlockersEnabled(forHost rawHost: String) -> Bool {
        let host = PrivacyDomainClassifier.normalizedHost(rawHost)
        let hostArg: String? = host.isEmpty ? nil : host
        return websitePolicyIndex(category: "Content Blockers", host: hostArg, defaultIndex: 0) == 0
    }

    /// Canonical Content Blockers setter (`0 = On`, `1 = Off`).
    func setContentBlockersEnabled(_ enabled: Bool, forHost rawHost: String) {
        let host = PrivacyDomainClassifier.normalizedHost(rawHost)
        guard !host.isEmpty else { return }
        setWebsitePolicy(category: "Content Blockers", host: host, index: enabled ? 0 : 1)
    }

    func pageZoomFactor(for url: URL?) -> Double {
        let host = Self.normalizedHost(from: url)
        let idx = websitePolicyIndex(category: "Page Zoom", host: host, defaultIndex: 3)
        let clamped = max(0, min(Self.pageZoomValues.count - 1, idx))
        return Self.pageZoomValues[clamped]
    }

    func setPageZoomFactor(_ factor: Double, for url: URL?) {
        guard let host = Self.normalizedHost(from: url), !host.isEmpty else { return }
        var bestIdx = 3
        var bestDiff = Double.greatestFiniteMagnitude
        for (idx, val) in Self.pageZoomValues.enumerated() {
            let diff = abs(val - factor)
            if diff < bestDiff {
                bestDiff = diff
                bestIdx = idx
            }
        }
        setWebsitePolicy(category: "Page Zoom", host: host, index: bestIdx)
    }

    // MARK: - Snapshot Dictionary for BrowserCore Live Sync

    func privacyPolicyDictionary() -> [String: Any] {
        let cbHosts = configuredHosts(for: "Content Blockers")
        var disabledHosts: [String] = []
        var enabledHosts: [String] = []
        for host in cbHosts {
            let idx = websitePolicyIndex(category: "Content Blockers", host: host, defaultIndex: 0)
            if idx == 1 {
                disabledHosts.append(host)
            } else if idx == 0 {
                enabledHosts.append(host)
            }
        }
        let micAllowedHosts = configuredHosts(for: "Microphone").filter {
            websitePolicyIndex(category: "Microphone", host: $0, defaultIndex: 0) == 2
        }
        let camAllowedHosts = configuredHosts(for: "Camera").filter {
            websitePolicyIndex(category: "Camera", host: $0, defaultIndex: 0) == 2
        }
        return [
            "preventCrossSiteTracking": preventCrossSiteTracking,
            "blockAllCookies": blockAllCookies,
            "advancedFingerprint": advancedFingerprintProtection,
            "advancedFingerprintScope": advancedFingerprintScope,
            "globalPrivacyControl": globalPrivacyControl,
            "httpsOnlyMode": httpsOnlyMode,
            "warnHTTP": warnBeforeHTTP,
            "stripTrackingParams": stripTrackingParams,
            "referrerTrimming": referrerTrimming,
            "webrtcIPProtection": webrtcIPProtection,
            "protectionLevel": privacyProtectionLevel.rawValue,
            "contentBlockersDefault": websiteDefaultPolicyIndex(category: "Content Blockers", defaultIndex: 0),
            "contentBlockersDisabledHosts": disabledHosts.sorted(),
            "contentBlockersEnabledHosts": enabledHosts.sorted(),
            "microphoneDefault": websiteDefaultPolicyIndex(category: "Microphone", defaultIndex: 0),
            "cameraDefault": websiteDefaultPolicyIndex(category: "Camera", defaultIndex: 0),
            "microphoneAllowedHosts": micAllowedHosts.sorted(),
            "cameraAllowedHosts": camAllowedHosts.sorted()
        ]
    }

    func enginePreferencesDictionary() -> [String: Any] {
        [
            "enableJavaScript": enableJavaScript,
            "warnFraudulent": warnFraudulentWebsites,
            "preventCrossSiteTracking": preventCrossSiteTracking,
            "blockAllCookies": blockAllCookies,
            "globalPrivacyControl": globalPrivacyControl,
            "webrtcIPProtection": webrtcIPProtection,
            "minimumFontSize": effectiveMinimumFontSize,
            "defaultEncoding": defaultEncodingCharset,
            "downloadDirectory": resolvedDownloadDirectoryPath,
            "askForEachDownload": askForEachDownload,
            "allowUnsignedExtensions": devAllowUnsignedExtensions,
            "autofillPasswords": bool(Key.autofillPasswords, default: true),
            "autofillAddresses": bool(Key.autofillAddresses, default: true),
            "autofillCards": bool(Key.autofillCards, default: true),
            "customStyleSheetPath": customStyleSheetPath
        ]
    }
}
