import AppKit
import Darwin
import UniformTypeIdentifiers

enum AppBrandManager {
    private typealias GetCurrentASNFn = @convention(c) () -> UnsafeRawPointer?
    private typealias SetInfoItemFn = @convention(c) (Int32, UnsafeRawPointer, CFString, CFTypeRef?, UnsafeMutablePointer<CFTypeRef?>?) -> OSStatus

    private struct LaunchServicesHandles {
        let getASN: GetCurrentASNFn
        let setInfoItem: SetInfoItemFn
        let displayNameKey: CFString
    }

    private static let lsHandles: LaunchServicesHandles? = {
        guard let cs = dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY),
              let getASNSym = dlsym(cs, "_LSGetCurrentApplicationASN"),
              let setInfoSym = dlsym(cs, "_LSSetApplicationInformationItem"),
              let keySym = dlsym(cs, "_kLSDisplayNameKey") else {
            return nil
        }
        return LaunchServicesHandles(
            getASN: unsafeBitCast(getASNSym, to: GetCurrentASNFn.self),
            setInfoItem: unsafeBitCast(setInfoSym, to: SetInfoItemFn.self),
            displayNameKey: keySym.assumingMemoryBound(to: CFString.self).pointee
        )
    }()

    /// Updates LaunchServices' `_kLSDisplayNameKey` for the running process so macOS's menu bar,
    /// Cmd+Tab switcher, Dock tooltip, Force Quit dialog, and Activity Monitor reflect the chosen name.
    @discardableResult
    static func setLaunchServicesDisplayName(_ name: String) -> Bool {
        guard let handles = lsHandles, let asn = handles.getASN() else { return false }
        return handles.setInfoItem(-2, asn, handles.displayNameKey, name as CFString, nil) == noErr
    }
}

enum AppIconManager {
    private static let stockSafariPaths: [String] = [
        "/System/Cryptexes/App/System/Applications/Safari.app",
        "/Applications/Safari.app"
    ]

    private static var cachedStockIcon: NSImage?
    private static var cachedStockAppearanceName: NSAppearance.Name?

    private static func rasterize(_ source: NSImage, appearance: NSAppearance?) -> NSImage? {
        let pixelSize = 1024
        let pointSize: CGFloat = 512
        guard let rep = NSBitmapImageRep(
            bitmapDataPlanes: nil,
            pixelsWide: pixelSize,
            pixelsHigh: pixelSize,
            bitsPerSample: 8,
            samplesPerPixel: 4,
            hasAlpha: true,
            isPlanar: false,
            colorSpaceName: .deviceRGB,
            bytesPerRow: 0,
            bitsPerPixel: 0
        ) else {
            return nil
        }
        rep.size = NSSize(width: pointSize, height: pointSize)
        NSGraphicsContext.saveGraphicsState()
        if let ctx = NSGraphicsContext(bitmapImageRep: rep) {
            NSGraphicsContext.current = ctx
            ctx.imageInterpolation = .high
            let drawBlock = {
                source.draw(
                    in: NSRect(x: 0, y: 0, width: pointSize, height: pointSize),
                    from: .zero,
                    operation: .copy,
                    fraction: 1.0
                )
            }
            if let appearance {
                appearance.performAsCurrentDrawingAppearance(drawBlock)
            } else {
                drawBlock()
            }
            ctx.flushGraphics()
        }
        NSGraphicsContext.restoreGraphicsState()
        let rendered = NSImage(size: NSSize(width: pointSize, height: pointSize))
        rendered.addRepresentation(rep)
        return rendered
    }

    static func stockSafariIcon(forceRefresh: Bool = false) -> NSImage? {
        let currentAppearance = NSApp?.effectiveAppearance
        let appearanceName = currentAppearance?.bestMatch(from: [.darkAqua, .aqua])
        if !forceRefresh, let cached = cachedStockIcon, cachedStockAppearanceName == appearanceName {
            return cached.copy() as? NSImage ?? cached
        }

        let fm = FileManager.default
        for rawPath in stockSafariPaths where fm.fileExists(atPath: rawPath) {
            // Resolve symlinks first (/Applications/Safari.app is a symlink to the Cryptex bundle);
            // otherwise NSWorkspace.icon(forFile:) returns an alias-badged icon with a shortcut arrow.
            let resolvedPath = URL(fileURLWithPath: rawPath).resolvingSymlinksInPath().path
            // Prefer a full-resolution (>= 512px) ICNS if present, otherwise rasterize Icon Services'
            // dynamic icon into a concrete 1024px bitmap matching the current system appearance so
            // AppKit/Dock never flattens it to 32px or drops the dynamic rep on theme/Dock refreshes.
            if let bundle = Bundle(path: resolvedPath) {
                let names = [bundle.object(forInfoDictionaryKey: "CFBundleIconFile") as? String,
                             bundle.object(forInfoDictionaryKey: "CFBundleIconName") as? String,
                             "AppIconUpdated", "AppIcon"].compactMap { $0 }
                for name in names {
                    let stem = (name as NSString).deletingPathExtension
                    if let url = bundle.url(forResource: stem, withExtension: "icns"),
                       let image = NSImage(contentsOf: url), image.isValid,
                       (image.representations.map(\.pixelsWide).max() ?? 0) >= 512 {
                        cachedStockIcon = image
                        cachedStockAppearanceName = appearanceName
                        return image.copy() as? NSImage ?? image
                    }
                }
            }
            let icon = NSWorkspace.shared.icon(forFile: resolvedPath)
            if icon.isValid {
                let finalImage: NSImage
                if let rasterized = rasterize(icon, appearance: currentAppearance) {
                    finalImage = rasterized
                } else if let copy = icon.copy() as? NSImage {
                    copy.size = NSSize(width: 512, height: 512)
                    finalImage = copy
                } else {
                    continue
                }
                cachedStockIcon = finalImage
                cachedStockAppearanceName = appearanceName
                return finalImage.copy() as? NSImage ?? finalImage
            }
        }
        return nil
    }

    static func bundledSafariumIcon() -> NSImage? {
        if let url = Bundle.main.url(forResource: "SafariumAppIcon", withExtension: "icns"),
           let img = NSImage(contentsOf: url) {
            return img
        }
        if let url = Bundle.main.url(forResource: "AppIcon", withExtension: "icns"),
           let img = NSImage(contentsOf: url) {
            return img
        }
        return NSImage(named: NSImage.applicationIconName)
    }

    private static let bundleSyncQueue = DispatchQueue(label: "com.safarium.bundle-branding-sync", qos: .utility)

    static func makeICNSData(from source: NSImage) -> Data? {
        let entries: [(tag: String, px: Int)] = [
            ("ic07", 128),
            ("ic08", 256),
            ("ic09", 512),
            ("ic10", 1024)
        ]
        var body = Data()
        for entry in entries {
            guard let rep = NSBitmapImageRep(
                bitmapDataPlanes: nil,
                pixelsWide: entry.px,
                pixelsHigh: entry.px,
                bitsPerSample: 8,
                samplesPerPixel: 4,
                hasAlpha: true,
                isPlanar: false,
                colorSpaceName: .deviceRGB,
                bytesPerRow: 0,
                bitsPerPixel: 0
            ) else {
                return nil
            }
            let pt = CGFloat(entry.px)
            rep.size = NSSize(width: pt, height: pt)
            NSGraphicsContext.saveGraphicsState()
            if let ctx = NSGraphicsContext(bitmapImageRep: rep) {
                NSGraphicsContext.current = ctx
                ctx.imageInterpolation = .high
                source.draw(
                    in: NSRect(x: 0, y: 0, width: pt, height: pt),
                    from: .zero,
                    operation: .copy,
                    fraction: 1.0
                )
                ctx.flushGraphics()
            }
            NSGraphicsContext.restoreGraphicsState()
            guard let png = rep.representation(using: .png, properties: [:]) else { return nil }
            body.append(contentsOf: entry.tag.utf8)
            var chunkLen = UInt32(8 + png.count).bigEndian
            body.append(Data(bytes: &chunkLen, count: 4))
            body.append(png)
        }
        var out = Data("icns".utf8)
        var totalLen = UInt32(8 + body.count).bigEndian
        out.append(Data(bytes: &totalLen, count: 4))
        out.append(body)
        return out
    }

    private static func runProcess(_ launchPath: String, _ arguments: [String]) -> (status: Int32, stdout: String) {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: launchPath)
        proc.arguments = arguments
        let pipe = Pipe()
        proc.standardOutput = pipe
        proc.standardError = FileHandle.nullDevice
        do {
            try proc.run()
            let data = pipe.fileHandleForReading.readDataToEndOfFile()
            proc.waitUntilExit()
            return (proc.terminationStatus, String(data: data, encoding: .utf8) ?? "")
        } catch {
            return (-1, "")
        }
    }

    private static func pinnedDevelopmentIdentity() -> String? {
        let pin = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/SafariumBuild/signing-identity")
        guard let id = try? String(contentsOf: pin, encoding: .utf8).trimmingCharacters(in: .whitespacesAndNewlines),
              id.count == 40, id.allSatisfy({ $0.isHexDigit }) else { return nil }
        let result = runProcess("/usr/bin/security", ["find-identity", "-v", "-p", "codesigning"])
        guard result.status == 0, result.stdout.split(separator: "\n").contains(where: {
            $0.contains("Apple Development:") && !$0.contains("CSSMERR") && !$0.contains("REVOKED") &&
            $0.split(whereSeparator: { $0.isWhitespace }).dropFirst().first == Substring(id)
        }) else { return nil }
        return id
    }

    private static func updateDockPersistentLabel(bundleID: String, desiredLabel: String) -> Bool {
        let domain = "com.apple.dock" as CFString
        let key = "persistent-apps" as CFString
        CFPreferencesAppSynchronize(domain)
        guard let raw = CFPreferencesCopyAppValue(key, domain) as? [[String: Any]] else {
            return false
        }
        var updated = raw
        var changed = false
        for i in updated.indices {
            guard var tileData = updated[i]["tile-data"] as? [String: Any],
                  (tileData["bundle-identifier"] as? String) == bundleID else {
                continue
            }
            if (tileData["file-label"] as? String) != desiredLabel {
                tileData["file-label"] = desiredLabel
                updated[i]["tile-data"] = tileData
                changed = true
            }
        }
        guard changed else { return false }
        CFPreferencesSetAppValue(key, updated as CFArray, domain)
        CFPreferencesAppSynchronize(domain)
        return true
    }

    /// Synchronizes the `.app` bundle's on-disk `AppIcon.icns`, `Info.plist` display name, and Dock
    /// `file-label` so the chosen Safari/Safarium branding persists across quits, Dock restarts, and reboots.
    static func syncPersistentBundleBranding(safariIcon: NSImage?, force: Bool = false) {
        guard ProcessInfo.processInfo.environment["SAFARIUM_USER_DATA_DIR"] == nil else { return }
        let bundleURL = Bundle.main.bundleURL
        guard bundleURL.pathExtension == "app" else { return }

        let useStock = BrowserSettings.shared.useStockSafariAppIcon
        let desiredName = BrowserSettings.shared.effectiveAppDisplayName
        let bundleID = Bundle.main.bundleIdentifier ?? "com.safarium.browser"
        let icnsData = useStock ? safariIcon.flatMap { makeICNSData(from: $0) } : nil

        bundleSyncQueue.async {
            // Do not rewrite sealed resources if we cannot restore the build identity.
            guard let identity = pinnedDevelopmentIdentity() else { return }
            let fm = FileManager.default
            let contentsURL = bundleURL.appendingPathComponent("Contents", isDirectory: true)
            let resourcesURL = contentsURL.appendingPathComponent("Resources", isDirectory: true)
            let stockIconURL = resourcesURL.appendingPathComponent("SafariAppIcon.icns")
            let infoPlistURL = contentsURL.appendingPathComponent("Info.plist")

            var bundleChanged = false

            // Remove any legacy Icon\r custom icon detritus so IconServices reads CFBundleIconFile cleanly
            // and codesign stays strictly valid.
            let legacyIconURL = bundleURL.appendingPathComponent("Icon\r")
            if fm.fileExists(atPath: legacyIconURL.path) {
                try? fm.removeItem(at: legacyIconURL)
                _ = runProcess("/usr/bin/xattr", ["-d", "com.apple.FinderInfo", bundleURL.path])
                bundleChanged = true
            }

            // 1. Write SafariAppIcon.icns when stock icon is selected (using a distinct filename from AppIcon.icns
            //    so macOS IconServices computes a fresh digest and never serves the stale cached Safarium icon).
            let desiredIconFile = useStock ? "SafariAppIcon" : "AppIcon"
            if useStock, let icnsData, (force || !fm.fileExists(atPath: stockIconURL.path)) {
                if (try? icnsData.write(to: stockIconURL, options: .atomic)) != nil {
                    bundleChanged = true
                }
            }

            // 2. Sync CFBundleName, CFBundleDisplayName, and CFBundleIconFile in Info.plist
            if let plistData = try? Data(contentsOf: infoPlistURL),
               var plist = (try? PropertyListSerialization.propertyList(from: plistData, options: [], format: nil)) as? [String: Any] {
                let curName = plist["CFBundleName"] as? String
                let curDisplay = plist["CFBundleDisplayName"] as? String
                let curIconFile = plist["CFBundleIconFile"] as? String
                if curName != desiredName || curDisplay != desiredName || curIconFile != desiredIconFile {
                    plist["CFBundleName"] = desiredName
                    plist["CFBundleDisplayName"] = desiredName
                    plist["CFBundleIconFile"] = desiredIconFile
                    if let outData = try? PropertyListSerialization.data(fromPropertyList: plist, format: .xml, options: 0),
                       (try? outData.write(to: infoPlistURL, options: .atomic)) != nil {
                        bundleChanged = true
                    }
                }
            }

            // 3. Re-sign and re-register if the bundle changed
            if bundleChanged {
                let signed = runProcess("/usr/bin/codesign", [
                    "--force", "--sign", identity, "--preserve-metadata=entitlements", bundleURL.path
                ])
                guard signed.status == 0 else {
                    NSLog("Unable to restore the pinned signature after Dock branding changed.")
                    return
                }
                try? fm.setAttributes([.modificationDate: Date()], ofItemAtPath: bundleURL.path)
                _ = runProcess(
                    "/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister",
                    ["-f", bundleURL.path]
                )
            }

            // 4. Sync pinned Dock tile label
            let dockLabelChanged = updateDockPersistentLabel(bundleID: bundleID, desiredLabel: desiredName)

            if bundleChanged || dockLabelChanged {
                if bundleChanged {
                    // Clear Dock's per-user icon cache so Dock immediately reads the new CFBundleIconFile
                    // instead of serving the previously cached icon when Safarium is quit or after a reboot.
                    var buf = [CChar](repeating: 0, count: Int(PATH_MAX))
                    if confstr(_CS_DARWIN_USER_CACHE_DIR, &buf, buf.count) > 0 {
                        let cacheDir = String(cString: buf)
                        let dockCacheURL = URL(fileURLWithPath: cacheDir, isDirectory: true)
                            .appendingPathComponent("com.apple.dock.iconcache")
                        try? fm.removeItem(at: dockCacheURL)
                    }
                }
                DispatchQueue.main.async {
                    NSWorkspace.shared.noteFileSystemChanged(bundleURL.path)
                }
                _ = runProcess("/usr/bin/killall", ["Dock"])
            }
        }
    }

    static func applyCurrentPreference(forceRefresh: Bool = false) {
        let useStock = BrowserSettings.shared.useStockSafariAppIcon
        if useStock, let safariIcon = stockSafariIcon(forceRefresh: forceRefresh) {
            NSApp.applicationIconImage = safariIcon
            let tileSize = NSApp.dockTile.size
            let imageView: NSImageView
            if let existing = NSApp.dockTile.contentView as? NSImageView {
                imageView = existing
                imageView.frame = NSRect(origin: .zero, size: tileSize)
            } else {
                imageView = NSImageView(frame: NSRect(origin: .zero, size: tileSize))
                imageView.imageScaling = .scaleProportionallyUpOrDown
                imageView.imageAlignment = .alignCenter
                NSApp.dockTile.contentView = imageView
            }
            imageView.image = safariIcon
            NSApp.dockTile.display()
            syncPersistentBundleBranding(safariIcon: safariIcon, force: forceRefresh)
        } else {
            NSApp.dockTile.contentView = nil
            NSApp.applicationIconImage = bundledSafariumIcon()
            NSApp.dockTile.display()
            syncPersistentBundleBranding(safariIcon: nil, force: forceRefresh)
        }
    }
}

final class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate {
    private var engine: BrowserEngine!
    private var windowControllers: [SafariWindowController] = []
    private var importWindowController: ImportDataWindowController?
    private var settingsWindowController: SafariSettingsWindowController?
    private var privacyReportWindowController: PrivacyReportWindowController?

    private var appMenuTopItem: NSMenuItem?
    private var appMenuRef: NSMenu?
    private var aboutAppMenuItem: NSMenuItem?
    private var appExtensionsMenuItem: NSMenuItem?
    private var hideAppMenuItem: NSMenuItem?
    private var quitAppMenuItem: NSMenuItem?
    private var helpSettingsMenuItem: NSMenuItem?
    private var fileMenuRef: NSMenu?
    private var saveAsMenuItem: NSMenuItem?
    private var shareMenuItem: NSMenuItem?
    private var settingsForDomainMenuItem: NSMenuItem?
    private var importFromBrowserSubmenu: NSMenu?
    private var viewMenuRef: NSMenu?
    private var toggleSidebarMenuItem: NSMenuItem?
    private var toggleOverviewMenuItem: NSMenuItem?
    private var toggleFavoritesBarMenuItem: NSMenuItem?
    private var tabLayoutSubmenu: NSMenu?
    private var textEncodingSubmenu: NSMenu?
    private var historyMenuRef: NSMenu?
    private var recentlyClosedSubmenu: NSMenu?
    /// Windows closed this session (most recent last), as Safari lists them under History > Recently Closed.
    private struct ClosedWindowRecord {
        let tabs: [(url: URL, title: String)]
        let frame: NSRect?
        let closedAt: CFAbsoluteTime
    }
    private var recentlyClosedWindows: [ClosedWindowRecord] = []
    private var isTerminatingApp = false
    private var isHandlingExternalTermination = false
    private var isRestoringInitialSession = false
    private var didFinishInitialLaunch = false
    private var pendingExternalOpenURLs: [URL] = []
    private var terminationSignalSources: [DispatchSourceSignal] = []
    private var workspacePowerOffObserver: NSObjectProtocol?
    private var workspaceSessionResignObserver: NSObjectProtocol?
    private var workspaceIconRefreshObservers: [NSObjectProtocol] = []
    private var distributedThemeObserver: NSObjectProtocol?
    private var appAppearanceObservation: NSKeyValueObservation?
    private var sessionPersistWorkItem: DispatchWorkItem?
    private var lastPrivateWindowFrame: NSRect?
    private var closedNormalWindowFrames: [NSRect] = []
    private var closedPrivateWindowFrames: [NSRect] = []
    private var bookmarksMenuRef: NSMenu?
    private var favoritesSubmenu: NSMenu?
    private var windowMenuRef: NSMenu?
    private var muteTabMenuItem: NSMenuItem?
    private var muteOtherTabsMenuItem: NSMenuItem?
    private var moveTabToNewWindowMenuItem: NSMenuItem?
    private var developMenuItem: NSMenuItem?
    private var settingsObserver: NSObjectProtocol?
    private var websitePolicyObserver: NSObjectProtocol?
    private var isWipingAllData: Bool = false

    /// The window controller menu commands act on. A locked Private window is excluded, so no menu
    /// command can read, reveal or change its tabs until it is unlocked.
    var activeWindowController: SafariWindowController? {
        guard let resolved = resolvedActiveWindowController, !resolved.isPrivacyLocked else { return nil }
        return resolved
    }

    /// The frontmost Safarium window controller, locked or not (for window-level actions such as Close Window).
    private var resolvedActiveWindowController: SafariWindowController? {
        if let key = NSApp.keyWindow?.windowController as? SafariWindowController {
            return key
        }
        if let parentKey = NSApp.keyWindow?.parent?.windowController as? SafariWindowController {
            return parentKey
        }
        if let main = NSApp.mainWindow?.windowController as? SafariWindowController {
            return main
        }
        return windowControllers.last
    }

    private func dismissAllExtensionPopovers(restoreParentKey: Bool = true) {
        for wc in windowControllers {
            wc.dismissExtensionPopover(restoreParentKey: restoreParentKey)
        }
    }

    var openWindowCount: Int { windowControllers.count }

    /// Windows front to back (AI gate).
    var aiWindowControllers: [SafariWindowController] {
        let ordered = NSApp.orderedWindows.compactMap { $0.windowController as? SafariWindowController }
        return ordered + windowControllers.filter { wc in !ordered.contains { $0 === wc } }
    }

    /// Returns true if another open Safarium window with matching privacy mode exists besides `controller`.
    func hasOtherCompatibleWindow(besides controller: SafariWindowController) -> Bool {
        windowControllers.contains { other in
            other !== controller &&
            other.isPrivate == controller.isPrivate &&
            (other.window?.isVisible ?? false) &&
            !(other.window?.isMiniaturized ?? false)
        }
    }

    /// Finds the frontmost compatible Safarium window whose tab bar drop zone contains `screenPoint`.
    func tabBarDropTarget(
        atScreenPoint screenPoint: NSPoint,
        isPrivate: Bool,
        draggedTabID: String,
        excludingWindowController: SafariWindowController? = nil,
        extraVerticalHysteresis: CGFloat = 0.0
    ) -> TabBarDropTarget? {
        let ordered = NSApp.orderedWindows.compactMap { $0.windowController as? SafariWindowController }
        let candidates = ordered.isEmpty ? Array(windowControllers.reversed()) : ordered
        for controller in candidates {
            guard controller !== excludingWindowController,
                  controller.isPrivate == isPrivate,
                  let win = controller.window,
                  win.isVisible,
                  win.alphaValue > 0.05,
                  !win.isMiniaturized else { continue }
            if let target = controller.tabBarDropTarget(
                atScreenPoint: screenPoint,
                draggedTabID: draggedTabID,
                extraVerticalHysteresis: extraVerticalHysteresis
            ) {
                return target
            }
        }
        return nil
    }

    private func configureWindowController(_ controller: SafariWindowController) {
        controller.onOpenPrivacyReport = { [weak self] in
            self?.openPrivacyReportAction()
        }
        controller.onSessionStateDidChange = { [weak self] in
            self?.scheduleSessionPersistence()
        }
    }

    func recordLastPrivateWindowFrame(_ frame: NSRect) {
        guard frame.origin.x.isFinite, frame.origin.y.isFinite,
              frame.width >= SafariMetrics.minWindowWidth - 0.5,
              frame.height >= SafariMetrics.minWindowHeight - 0.5 else { return }
        lastPrivateWindowFrame = frame
    }

    private func recordClosedWindowFrame(_ frame: NSRect?, isPrivate: Bool) {
        guard !isTerminatingApp, !isWipingAllData, let frame,
              let clamped = BrowserSettings.shared.clampWindowFrame(frame) else { return }
        if isPrivate {
            lastPrivateWindowFrame = clamped
            closedPrivateWindowFrames.removeAll {
                abs($0.origin.x - clamped.origin.x) < 4 && abs($0.origin.y - clamped.origin.y) < 4
            }
            closedPrivateWindowFrames.append(clamped)
            if closedPrivateWindowFrames.count > 10 {
                closedPrivateWindowFrames.removeFirst(closedPrivateWindowFrames.count - 10)
            }
        } else {
            BrowserSettings.shared.saveLastClosedWindowFrame(clamped)
            BrowserSettings.shared.saveWindowFrame(clamped)
            closedNormalWindowFrames.removeAll {
                abs($0.origin.x - clamped.origin.x) < 4 && abs($0.origin.y - clamped.origin.y) < 4
            }
            closedNormalWindowFrames.append(clamped)
            if closedNormalWindowFrames.count > 10 {
                closedNormalWindowFrames.removeFirst(closedNormalWindowFrames.count - 10)
            }
        }
    }

    private func popNonCollidingClosedFrame(from stack: inout [NSRect], visibleOpenFrames: [NSRect]) -> NSRect? {
        for idx in stride(from: stack.count - 1, through: 0, by: -1) {
            guard let candidate = BrowserSettings.shared.clampWindowFrame(stack[idx]) else {
                stack.remove(at: idx)
                continue
            }
            let collides = visibleOpenFrames.contains { existing in
                abs(existing.origin.x - candidate.origin.x) < 16 && abs(existing.origin.y - candidate.origin.y) < 16
            }
            if !collides {
                stack.remove(at: idx)
                return candidate
            }
        }
        return nil
    }

    private func preferredFrameForNewWindow(isPrivate: Bool) -> NSRect? {
        let visibleOpenFrames: [NSRect] = windowControllers.compactMap { wc in
            guard let win = wc.window, win.isVisible, !win.isMiniaturized else { return nil }
            return win.frame
        }

        // 1. Prefer the most recently closed window's exact position (LIFO stack) when unobstructed.
        if isPrivate {
            if let closed = popNonCollidingClosedFrame(from: &closedPrivateWindowFrames, visibleOpenFrames: visibleOpenFrames) {
                return closed
            }
            if let closed = popNonCollidingClosedFrame(from: &closedNormalWindowFrames, visibleOpenFrames: visibleOpenFrames) {
                return closed
            }
        } else {
            if let closed = popNonCollidingClosedFrame(from: &closedNormalWindowFrames, visibleOpenFrames: visibleOpenFrames) {
                return closed
            }
        }

        // 2. Fall back to persisted last-closed / last-saved frame (e.g. across relaunches or after closing the only window).
        let persistedCandidates: [NSRect] = isPrivate
            ? [lastPrivateWindowFrame.flatMap { BrowserSettings.shared.clampWindowFrame($0) },
               BrowserSettings.shared.savedLastClosedWindowFrame(),
               BrowserSettings.shared.savedWindowFrame()].compactMap { $0 }
            : [BrowserSettings.shared.savedLastClosedWindowFrame(),
               BrowserSettings.shared.savedWindowFrame()].compactMap { $0 }

        for candidate in persistedCandidates {
            let collides = visibleOpenFrames.contains { existing in
                abs(existing.origin.x - candidate.origin.x) < 16 && abs(existing.origin.y - candidate.origin.y) < 16
            }
            if !collides {
                return candidate
            }
        }

        // 3. All remembered slots are occupied by open windows: cascade cleanly from the active window.
        guard let refFrame = (NSApp.keyWindow?.windowController is SafariWindowController ? NSApp.keyWindow?.frame : nil)
            ?? windowControllers.last?.window?.frame
            ?? persistedCandidates.first else {
            return nil
        }
        let refScreen = NSScreen.screens.first { $0.frame.intersects(refFrame) } ?? NSScreen.main
        let screen = refScreen?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1440, height: 900)
        let w = min(max(refFrame.width, SafariMetrics.minWindowWidth), screen.width)
        let h = min(max(refFrame.height, SafariMetrics.minWindowHeight), screen.height)
        let nextX = min(max(screen.minX, refFrame.origin.x + 28), max(screen.minX, screen.maxX - w - 12))
        let nextY = min(max(screen.minY + 12, refFrame.origin.y - 28), max(screen.minY, screen.maxY - h))
        return NSRect(x: round(nextX), y: round(nextY), width: round(w), height: round(h))
    }

    private func scheduleSessionPersistence() {
        guard !isRestoringInitialSession, !isWipingAllData, !isTerminatingApp else { return }
        sessionPersistWorkItem?.cancel()
        let item = DispatchWorkItem { [weak self] in
            self?.persistAllStateImmediately(flushDisk: true)
        }
        sessionPersistWorkItem = item
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.30, execute: item)
    }

    func persistAllStateImmediately(flushDisk: Bool = true, preserveLastWindowFrame: Bool = false) {
        sessionPersistWorkItem?.cancel()
        sessionPersistWorkItem = nil
        guard !isWipingAllData, !isRestoringInitialSession else { return }

        // Save in back-to-front order so the frontmost window is last (and restored on top).
        let orderedFrontToBack = aiWindowControllers.filter { !$0.isPrivate }
        let snapshots = orderedFrontToBack.reversed().compactMap { $0.sessionSnapshot(allowHidden: true) }
        if !snapshots.isEmpty {
            BrowserSettings.shared.saveWindowSession(snapshots, updatePrimaryFrame: !preserveLastWindowFrame)
        }
        settingsWindowController?.persistWindowPosition(allowHidden: true)
        privacyReportWindowController?.persistWindowFrame(allowHidden: true)
        if flushDisk {
            BrowserSettings.shared.flushToDisk()
        }
    }

    private func installTerminationSignalHandlers() {
        let signalsToCatch: [Int32] = [SIGTERM, SIGINT, SIGHUP, SIGQUIT]
        for source in terminationSignalSources {
            source.cancel()
        }
        terminationSignalSources.removeAll()
        for sig in signalsToCatch {
            signal(sig, SIG_IGN)
            let source = DispatchSource.makeSignalSource(signal: sig, queue: .main)
            source.setEventHandler { [weak self] in
                self?.handleExternalTerminationSignal(sig)
            }
            source.resume()
            terminationSignalSources.append(source)
        }
    }

    private func handleExternalTerminationSignal(_ sig: Int32) {
        NSLog("[Safarium] Received signal %d — saving state and attempting graceful quit", sig)
        // Always flush state immediately before anything can block or escalate to SIGKILL.
        persistAllStateImmediately(flushDisk: true)
        guard !isHandlingExternalTermination else { return }
        isHandlingExternalTermination = true
        isTerminatingApp = true

        // Unblock any active modal/sheet/popover so AppKit executes NSApp.terminate(nil) instead of ignoring it.
        dismissAllExtensionPopovers(restoreParentKey: false)
        for window in NSApp.windows {
            if let sheet = window.attachedSheet {
                window.endSheet(sheet, returnCode: .cancel)
            }
        }
        if NSApp.modalWindow != nil {
            NSApp.abortModal()
        }

        // Detached watchdog: if AppKit or Chromium stalls past 3s during an external quit, state is already saved;
        // flush once more and exit cleanly rather than hanging until the caller escalates to SIGKILL.
        DispatchQueue.global(qos: .userInteractive).asyncAfter(deadline: .now() + 3.0) {
            UserDefaults.standard.synchronize()
            _exit(0)
        }

        NSApp.terminate(nil)
    }

    /// Spawns a new `SafariWindowController` at `frame` and adopts a detached live tab without reloading.
    @discardableResult
    func openWindow(
        withTransferredTab transfer: DetachedTabTransfer,
        frame: NSRect,
        isPrivate: Bool,
        initialAlpha: CGFloat = 1.0
    ) -> SafariWindowController? {
        guard let engine else { return nil }
        let controller = SafariWindowController(engine: engine, isPrivate: isPrivate)
        configureWindowController(controller)
        controller.markInitialTabsHandled()
        windowControllers.append(controller)
        if let window = controller.window {
            window.alphaValue = initialAlpha
            window.setFrame(frame, display: false)
            window.layoutIfNeeded()
        }
        controller.acceptTransferredTab(transfer, atIndex: 0, activate: true, animatedTabBar: false)
        controller.showWindow(nil)
        return controller
    }

    @discardableResult
    func openNewWindow(url: URL? = nil, isPrivate: Bool = false, frame: NSRect? = nil) -> SafariWindowController? {
        guard let engine else { return nil }
        let targetFrame = frame ?? preferredFrameForNewWindow(isPrivate: isPrivate)
        let controller = SafariWindowController(engine: engine, isPrivate: isPrivate, initialFrameOverride: targetFrame)
        configureWindowController(controller)
        controller.markInitialTabsHandled()
        windowControllers.append(controller)
        if let window = controller.window {
            if let targetFrame = targetFrame.flatMap({ BrowserSettings.shared.clampWindowFrame($0) }) {
                window.setFrame(targetFrame, display: false)
            }
            controller.showWindow(nil)
            window.makeKeyAndOrderFront(nil)
        } else {
            controller.showWindow(nil)
        }
        let targetURL = url ?? URL(string: "safarium://start")!
        controller.createNewTab(url: targetURL, activate: true)
        if !isPrivate {
            scheduleSessionPersistence()
        }
        return controller
    }

    func recordClosedWindow(tabs: [(url: URL, title: String)], frame: NSRect?) {
        guard !isTerminatingApp, !tabs.isEmpty else { return }
        recentlyClosedWindows.append(ClosedWindowRecord(tabs: tabs, frame: frame, closedAt: CFAbsoluteTimeGetCurrent()))
        if recentlyClosedWindows.count > 10 { recentlyClosedWindows.removeFirst(recentlyClosedWindows.count - 10) }
    }

    /// True when the most recent close was a window (not a tab in the active window).
    private var lastClosedWasWindow: Bool {
        guard let last = recentlyClosedWindows.last else { return false }
        return last.closedAt > (activeWindowController?.lastTabClosedAt ?? 0)
    }

    private func reopenClosedWindow(at index: Int) {
        guard recentlyClosedWindows.indices.contains(index) else { return }
        let record = recentlyClosedWindows.remove(at: index)
        guard let first = record.tabs.first,
              let controller = openNewWindow(url: first.url, isPrivate: false, frame: record.frame) else { return }
        for tab in record.tabs.dropFirst() {
            controller.createNewTab(url: tab.url, activate: false)
        }
        scheduleSessionPersistence()
    }

    func windowControllerDidClose(_ controller: SafariWindowController) {
        let closedFrame = controller.eligibleFrameForPersistence(allowHidden: true)
        windowControllers.removeAll { $0 === controller }
        let hasAnyPrivateOpen = windowControllers.contains { $0.isPrivate }
        if !hasAnyPrivateOpen {
            engine?.resetPrivateSession()
        }
        if !isTerminatingApp && !isWipingAllData {
            recordClosedWindowFrame(closedFrame, isPrivate: controller.isPrivate)
            if windowControllers.contains(where: { !$0.isPrivate }) {
                persistAllStateImmediately(flushDisk: true, preserveLastWindowFrame: true)
            } else {
                BrowserSettings.shared.flushToDisk()
            }
        }
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        FirstLaunchPermissions.start()
        // Prevent macOS Sudden Termination from SIGKILLing us without saving state or closing Chromium cleanly.
        ProcessInfo.processInfo.disableSuddenTermination()
        // Catch external termination signals (SIGTERM, SIGINT, SIGHUP, SIGQUIT) so state is saved & quit is graceful.
        installTerminationSignalHandlers()
        workspacePowerOffObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.willPowerOffNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.persistAllStateImmediately(flushDisk: true)
        }
        workspaceSessionResignObserver = NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.sessionDidResignActiveNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.persistAllStateImmediately(flushDisk: true)
        }
        // Disable macOS/Chromium built-in HistorySwiper circular Back/Forward arrow overlay;
        // Safarium's native SwipeNavigationController owns 120Hz Safari page-slide gestures exclusively.
        UserDefaults.standard.set(false, forKey: "AppleEnableSwipeNavigateWithScrolls")
        AppIconManager.applyCurrentPreference()
        ProcessInfo.processInfo.processName = BrowserSettings.shared.effectiveAppDisplayName
        setupMainMenu()
        applyAppDisplayName()
        installAppIdentityObservers()
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            self.applyAppDisplayName()
            AppIconManager.applyCurrentPreference()
            AIGate.shared.start(app: self)
        }
        if ProcessInfo.processInfo.environment["SAFARIUM_FREEZE_DEBUG"] != nil {
            // Debug-only hook for automated animation measurements (scripts/flicker): toggles Tab Overview through the
            // same path as the toolbar button while the app stays in the background.
            DistributedNotificationCenter.default().addObserver(
                forName: Notification.Name("SafariumDebugToggleTabOverview"), object: nil, queue: .main
            ) { [weak self] _ in
                self?.activeWindowController?.toggleTabOverview()
            }
            installFreezeDebugTabAndExtensionHooks()
        }
        if ProcessInfo.processInfo.environment["SAFARIUM_SCROLL_DEBUG"] != nil {
            // Debug-only hook for scroll/overshoot measurements (scripts/flicker/fling.sh): replays a 120 Hz trackpad
            // gesture (finger phase + momentum) through the app's own event queue, so the scroll monitor, the elastic
            // engine and Chromium all see it exactly like a real trackpad, while the app stays in the background.
            DistributedNotificationCenter.default().addObserver(
                forName: Notification.Name("SafariumDebugFling"), object: nil, queue: .main
            ) { [weak self] note in
                // An open video fullscreen window takes the gesture (as for the pinch below), else the browser window.
                let fullscreen = NSApp.windows.first { $0 is HTMLVideoFullscreenWindow && $0.isVisible }
                guard let window = fullscreen ?? self?.activeWindowController?.window else { return }
                let spec = (note.object as? String) ?? "40 8 60 0.955"
                DebugTrackpadReplay.run(spec: spec, in: window)
            }
            // "front" lifts the window above other apps without activating it (an occluded window gets almost no
            // main-thread frames, which distorts scroll telemetry); "back" sends it behind them again.
            DistributedNotificationCenter.default().addObserver(
                forName: Notification.Name("SafariumDebugOrderWindow"), object: nil, queue: .main
            ) { [weak self] note in
                guard let window = self?.activeWindowController?.window else { return }
                if (note.object as? String) == "back" { window.orderBack(nil) } else { window.orderFrontRegardless() }
            }
            DistributedNotificationCenter.default().addObserver(
                forName: Notification.Name("SafariumDebugPinch"), object: nil, queue: .main
            ) { [weak self] note in
                // An open video fullscreen window takes the pinch (its own zoom), else the browser window.
                let fullscreen = NSApp.windows.first { $0 is HTMLVideoFullscreenWindow && $0.isVisible }
                guard let window = fullscreen ?? self?.activeWindowController?.window else { return }
                DebugTrackpadReplay.pinch(spec: (note.object as? String) ?? "-1.2 0.45", in: window)
            }
            // "point x y" runs a trackpad Look Up (force click / three-finger tap) at a window point (top-left origin);
            // "menu x y word" runs the context menu's Look Up for the page's selection as if right-clicked at x y.
            DistributedNotificationCenter.default().addObserver(
                forName: Notification.Name("SafariumDebugLookUp"), object: nil, queue: .main
            ) { [weak self] note in
                guard let controller = self?.activeWindowController, let window = controller.window else { return }
                let spec = (note.object as? String) ?? "selection"
                let parts = spec.split(separator: " ")
                if parts.first == "menu", parts.count == 4, let x = Double(parts[1]), let y = Double(parts[2]) {
                    controller.debugLookUp(text: String(parts[3]), at: NSPoint(x: x, y: y))
                } else {
                    DebugTrackpadReplay.lookUp(spec: spec, in: window) { [weak controller] in controller?.debugForegroundWebTab }
                }
            }
            DistributedNotificationCenter.default().addObserver(
                forName: Notification.Name("SafariumDebugNotifyMe"), object: nil, queue: .main
            ) { [weak self] note in
                self?.activeWindowController?.debugNotifyMe(open: (note.object as? String) != "close")
            }
            DistributedNotificationCenter.default().addObserver(
                forName: Notification.Name("SafariumDebugNewTab"), object: nil, queue: .main
            ) { [weak self] _ in
                _ = self?.activeWindowController?.createNewTab(url: nil, activate: true)
            }
        }
        NotificationCenter.default.addObserver(
            forName: Notification.Name("SXEngineRuntimeRequestNewWindowNotification"),
            object: nil,
            queue: .main
        ) { [weak self] note in
            guard let self, let url = note.userInfo?["url"] as? URL else { return }
            self.openNewWindow(url: url, isPrivate: false)
        }

        // Prefer real ChromiumBrowserEngine when linked & ready; cleanly fall back to MockBrowserEngine if unavailable.
        let chromium = ChromiumBrowserEngine()
        do {
            try chromium.start()
            self.engine = chromium
            NSLog("[Safarium] Running with engine: %@", chromium.engineName)
        } catch {
            NSLog("[Safarium] ChromiumBrowserEngine failed to start (%@); falling back to MockBrowserEngine", error.localizedDescription)
            let mock = MockBrowserEngine()
            try? mock.start()
            self.engine = mock
        }

        // Re-assert POSIX signal handlers after Chromium/CEF initialization in case CEF installed its own handlers.
        installTerminationSignalHandlers()

        AssetLoader.shared.pruneHistoryIfNeeded()
        engine.applySettings(BrowserSettings.shared.enginePreferencesDictionary())
        engine.syncPrivacyPolicy(BrowserSettings.shared.privacyPolicyDictionary())

        NotifyMeService.shared.start(with: engine)

        settingsObserver = NotificationCenter.default.addObserver(
            forName: .safariumSettingsDidChange,
            object: nil,
            queue: .main
        ) { [weak self] note in
            guard let self else { return }
            self.engine?.applySettings(BrowserSettings.shared.enginePreferencesDictionary())
            self.engine?.syncPrivacyPolicy(BrowserSettings.shared.privacyPolicyDictionary())
            let key = note.userInfo?["key"] as? String ?? ""
            if key == BrowserSettings.Key.removeHistory {
                AssetLoader.shared.pruneHistoryIfNeeded()
            } else if key == BrowserSettings.Key.useStockSafariAppIcon {
                AppIconManager.applyCurrentPreference(forceRefresh: true)
            } else if key == BrowserSettings.Key.useSafariAppName {
                self.applyAppDisplayName()
                AppIconManager.syncPersistentBundleBranding(
                    safariIcon: BrowserSettings.shared.useStockSafariAppIcon ? AppIconManager.stockSafariIcon() : nil,
                    force: false
                )
            } else if key == BrowserSettings.Key.showDeveloperFeatures {
                self.developMenuItem?.isHidden = !BrowserSettings.shared.showDeveloperFeatures
            }
        }

        websitePolicyObserver = NotificationCenter.default.addObserver(
            forName: .safariumWebsitePoliciesDidChange,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.engine?.syncPrivacyPolicy(BrowserSettings.shared.privacyPolicyDictionary())
        }

        let hasInitialURLOverride = (ProcessInfo.processInfo.environment["SAFARIUM_INITIAL_URL"] != nil)
        let opensMode = BrowserSettings.shared.opensWithIndex
        let startPrivate = !hasInitialURLOverride && (opensMode == 3)
        let savedSessionWindows = (!hasInitialURLOverride && !startPrivate && engine.isRealChromium && (opensMode == 0 || opensMode == 1))
            ? BrowserSettings.shared.savedWindowSessionWithHistory()
            : []

        if savedSessionWindows.count > 1 {
            isRestoringInitialSession = true
            defer { isRestoringInitialSession = false }
            for saved in savedSessionWindows {
                let controller = SafariWindowController(engine: engine, isPrivate: false, initialFrameOverride: saved.frame)
                configureWindowController(controller)
                controller.markInitialTabsHandled()
                self.windowControllers.append(controller)
                if let window = controller.window {
                    if let savedFrame = saved.frame {
                        window.setFrame(savedFrame, display: false)
                    }
                    DesktopSpacePlacer.moveWindowToDesktopIfRequested(window)
                    controller.showWindow(nil)
                    window.makeKeyAndOrderFront(nil)
                } else {
                    controller.showWindow(nil)
                }
                for (idx, u) in saved.urls.enumerated() {
                    let tab = controller.createNewTab(url: u, activate: idx == saved.activeIndex)
                    if idx < saved.tabHistories.count {
                        let h = saved.tabHistories[idx]
                        tab.restoreBackForwardHistory(backURLs: h.backURLs, forwardURLs: h.forwardURLs)
                    }
                }
            }
        } else {
            isRestoringInitialSession = true
            let singleFrameOverride = savedSessionWindows.first?.frame
            let controller = SafariWindowController(engine: engine, isPrivate: startPrivate, initialFrameOverride: singleFrameOverride)
            configureWindowController(controller)
            self.windowControllers.append(controller)
            if let window = controller.window {
                if let singleFrameOverride {
                    window.setFrame(singleFrameOverride, display: false)
                }
                DesktopSpacePlacer.moveWindowToDesktopIfRequested(window)
                controller.showWindow(nil)
                window.makeKeyAndOrderFront(nil)
            } else {
                controller.showWindow(nil)
            }
            controller.openInitialTabsIfNeeded()
            isRestoringInitialSession = false
        }

        // Only activate onto foreground if not explicitly targeting background Desktop 2
        if ProcessInfo.processInfo.environment["SAFARIUM_DESKTOP"] == nil {
            NSApp.activate(ignoringOtherApps: true)
        }
        didFinishInitialLaunch = true
        if !pendingExternalOpenURLs.isEmpty {
            let queued = pendingExternalOpenURLs
            pendingExternalOpenURLs.removeAll()
            openExternalURLs(queued)
        }
    }

    func application(_ application: NSApplication, open urls: [URL]) {
        let supported = urls.filter { url in
            let scheme = url.scheme?.lowercased() ?? ""
            return scheme == "http" || scheme == "https" || scheme == "file"
        }
        guard !supported.isEmpty else { return }
        if !didFinishInitialLaunch {
            pendingExternalOpenURLs.append(contentsOf: supported)
            return
        }
        openExternalURLs(supported)
    }

    private func openExternalURLs(_ urls: [URL]) {
        guard !urls.isEmpty else { return }
        let targetController: SafariWindowController
        if let existing = activeWindowController ?? windowControllers.first(where: { !$0.isPrivate }) ?? windowControllers.first {
            targetController = existing
        } else {
            openNewWindow(url: urls.first, isPrivate: false)
            if urls.count > 1, let created = activeWindowController ?? windowControllers.last {
                for url in urls.dropFirst() {
                    created.createNewTab(url: url, activate: true)
                }
            }
            NSApp.activate(ignoringOtherApps: true)
            return
        }
        for url in urls {
            targetController.createNewTab(url: url, activate: true)
        }
        targetController.showWindow(nil)
        targetController.window?.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        if !isWipingAllData {
            persistAllStateImmediately(flushDisk: true)
        }
        return .terminateNow
    }

    func applicationDidBecomeActive(_ notification: Notification) {
        NotifyMeService.shared.refreshNotificationPermission()
        if BrowserSettings.shared.useSafariAppName {
            applyAppDisplayName()
        }
        if BrowserSettings.shared.useStockSafariAppIcon {
            AppIconManager.applyCurrentPreference()
        }
    }

    func applicationWillResignActive(_ notification: Notification) {
        persistAllStateImmediately(flushDisk: true)
    }

    func applicationWillHide(_ notification: Notification) {
        persistAllStateImmediately(flushDisk: true)
    }

    func applicationWillTerminate(_ notification: Notification) {
        isTerminatingApp = true
        AIGate.shared.stop()
        NotifyMeService.shared.stop()
        if ProcessInfo.processInfo.environment["SAFARIUM_QUIT_DEBUG"] != nil {
            FileHandle.standardError.write(String(format: "[Quit] %.3f applicationWillTerminate\n", CFAbsoluteTimeGetCurrent()).data(using: .utf8)!)
        }
        if let settingsObserver {
            NotificationCenter.default.removeObserver(settingsObserver)
            self.settingsObserver = nil
        }
        if let websitePolicyObserver {
            NotificationCenter.default.removeObserver(websitePolicyObserver)
            self.websitePolicyObserver = nil
        }
        if let workspacePowerOffObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(workspacePowerOffObserver)
            self.workspacePowerOffObserver = nil
        }
        if let workspaceSessionResignObserver {
            NSWorkspace.shared.notificationCenter.removeObserver(workspaceSessionResignObserver)
            self.workspaceSessionResignObserver = nil
        }
        for observer in workspaceIconRefreshObservers {
            NSWorkspace.shared.notificationCenter.removeObserver(observer)
        }
        workspaceIconRefreshObservers.removeAll()
        if let distributedThemeObserver {
            DistributedNotificationCenter.default().removeObserver(distributedThemeObserver)
            self.distributedThemeObserver = nil
        }
        appAppearanceObservation?.invalidate()
        appAppearanceObservation = nil
        guard !isWipingAllData else { return }
        persistAllStateImmediately(flushDisk: true)
        // Take every window off screen first: the engine shutdown below waits for page processes to close (up to a
        // second for a busy page), and quitting used to leave the windows up for that whole time.
        for window in NSApp.windows where window.isVisible {
            window.orderOut(nil)
        }
        CATransaction.flush()
        engine?.shutdown()
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        return false
    }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        if !flag {
            if let existing = windowControllers.first {
                existing.showWindow(nil)
                existing.window?.makeKeyAndOrderFront(nil)
                existing.openInitialTabsIfNeeded()
            } else {
                openNewWindow(url: nil, isPrivate: false)
            }
        }
        return true
    }

    // MARK: - Menu Bar & Keyboard Shortcuts

    private func menuIcon(_ symbolName: String) -> NSImage? {
        NSImage(systemSymbolName: symbolName, accessibilityDescription: nil)
    }

    private func makeMenuItem(
        _ title: String,
        action: Selector?,
        keyEquivalent: String = "",
        modifiers: NSEvent.ModifierFlags? = nil,
        symbol: String? = nil,
        tag: Int = 0
    ) -> NSMenuItem {
        let item = NSMenuItem(title: title, action: action, keyEquivalent: keyEquivalent)
        if let modifiers {
            item.keyEquivalentModifierMask = modifiers
        }
        if let symbol {
            item.image = menuIcon(symbol)
        }
        item.tag = tag
        return item
    }

    private func installAppIdentityObservers() {
        let refreshIdentity: (_ forceIconRefresh: Bool) -> Void = { [weak self] forceIconRefresh in
            guard let self else { return }
            if BrowserSettings.shared.useSafariAppName {
                self.applyAppDisplayName()
            }
            if BrowserSettings.shared.useStockSafariAppIcon {
                AppIconManager.applyCurrentPreference(forceRefresh: forceIconRefresh)
            }
        }

        appAppearanceObservation = NSApp.observe(\.effectiveAppearance, options: [.new]) { _, _ in
            DispatchQueue.main.async {
                refreshIdentity(true)
            }
        }

        distributedThemeObserver = DistributedNotificationCenter.default().addObserver(
            forName: Notification.Name("AppleInterfaceThemeChangedNotification"),
            object: nil,
            queue: .main
        ) { _ in
            refreshIdentity(true)
        }

        let wsCenter = NSWorkspace.shared.notificationCenter
        let wakeNames: [NSNotification.Name] = [
            NSWorkspace.didWakeNotification,
            NSWorkspace.screensDidWakeNotification,
            NSWorkspace.sessionDidBecomeActiveNotification
        ]
        for name in wakeNames {
            let obs = wsCenter.addObserver(forName: name, object: nil, queue: .main) { _ in
                refreshIdentity(false)
            }
            workspaceIconRefreshObservers.append(obs)
        }
        let dockLaunchObs = wsCenter.addObserver(
            forName: NSWorkspace.didLaunchApplicationNotification,
            object: nil,
            queue: .main
        ) { note in
            let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication
            if app?.bundleIdentifier == "com.apple.dock" {
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.35) {
                    refreshIdentity(false)
                }
            }
        }
        workspaceIconRefreshObservers.append(dockLaunchObs)
    }

    private func applyAppDisplayName() {
        let name = BrowserSettings.shared.effectiveAppDisplayName
        AppBrandManager.setLaunchServicesDisplayName(name)
        ProcessInfo.processInfo.processName = name
        appMenuTopItem?.title = name
        appMenuRef?.title = name
        aboutAppMenuItem?.title = "About \(name)"
        appExtensionsMenuItem?.title = "\(name) Extensions…"
        hideAppMenuItem?.title = "Hide \(name)"
        quitAppMenuItem?.title = "Quit \(name)"
        helpSettingsMenuItem?.title = "\(name) Settings…"
        appMenuRef?.update()
        for wc in windowControllers {
            wc.refreshAppDisplayName()
        }
    }

    @objc private func showAboutPanelAction() {
        let name = BrowserSettings.shared.effectiveAppDisplayName
        var options: [NSApplication.AboutPanelOptionKey: Any] = [
            .applicationName: name
        ]
        if let icon = NSApp.applicationIconImage {
            options[.applicationIcon] = icon
        }
        NSApp.orderFrontStandardAboutPanel(options: options)
    }

    private func setupMainMenu() {
        let mainMenu = NSMenu()
        let appName = BrowserSettings.shared.effectiveAppDisplayName

        // 1. App Menu (Safarium / Safari)
        let appMenuItem = NSMenuItem(title: appName, action: nil, keyEquivalent: "")
        self.appMenuTopItem = appMenuItem
        let appMenu = NSMenu(title: appName)
        appMenu.delegate = self
        self.appMenuRef = appMenu

        let aboutItem = makeMenuItem("About \(appName)", action: #selector(showAboutPanelAction))
        self.aboutAppMenuItem = aboutItem
        appMenu.addItem(aboutItem)
        let extItem = makeMenuItem("\(appName) Extensions…", action: #selector(manageExtensionsAction))
        self.appExtensionsMenuItem = extItem
        appMenu.addItem(extItem)
        appMenu.addItem(.separator())
        appMenu.addItem(makeMenuItem("Settings…", action: #selector(openSettingsAction), keyEquivalent: ",", symbol: "gearshape"))
        appMenu.addItem(makeMenuItem("Privacy Report…", action: #selector(openPrivacyReportAction), symbol: "shield.lefthalf.filled"))
        appMenu.addItem(makeMenuItem("Privacy Settings…", action: #selector(openPrivacySettingsAction), symbol: "shield.lefthalf.filled"))
        appMenu.addItem(.separator())

        let siteSettingsItem = makeMenuItem("Settings for This Website…", action: #selector(openWebsiteSettingsAction))
        self.settingsForDomainMenuItem = siteSettingsItem
        appMenu.addItem(siteSettingsItem)
        appMenu.addItem(makeMenuItem("Clear History…", action: #selector(clearHistoryAction)))
        appMenu.addItem(makeMenuItem("Clear All Data…", action: #selector(clearAllDataAction)))
        appMenu.addItem(.separator())

        let servicesItem = NSMenuItem(title: "Services", action: nil, keyEquivalent: "")
        let servicesMenu = NSMenu(title: "Services")
        servicesItem.submenu = servicesMenu
        appMenu.addItem(servicesItem)
        NSApp.servicesMenu = servicesMenu
        appMenu.addItem(.separator())

        let hideItem = makeMenuItem("Hide \(appName)", action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        self.hideAppMenuItem = hideItem
        appMenu.addItem(hideItem)
        appMenu.addItem(makeMenuItem("Hide Others", action: #selector(NSApplication.hideOtherApplications(_:)), keyEquivalent: "h", modifiers: [.command, .option]))
        appMenu.addItem(makeMenuItem("Show All", action: #selector(NSApplication.unhideAllApplications(_:))))
        appMenu.addItem(.separator())
        let quitItem = makeMenuItem("Quit \(appName)", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        self.quitAppMenuItem = quitItem
        appMenu.addItem(quitItem)

        appMenuItem.submenu = appMenu
        mainMenu.addItem(appMenuItem)

        // 2. File Menu
        let fileMenuItem = NSMenuItem()
        let fileMenu = NSMenu(title: "File")
        fileMenu.delegate = self
        self.fileMenuRef = fileMenu

        fileMenu.addItem(makeMenuItem("New Window", action: #selector(newWindowAction), keyEquivalent: "n"))
        fileMenu.addItem(makeMenuItem("New Private Window", action: #selector(newPrivateWindowAction), keyEquivalent: "N", modifiers: [.command, .shift]))
        fileMenu.addItem(makeMenuItem("New Tab", action: #selector(newTabAction), keyEquivalent: "t"))
        fileMenu.addItem(makeMenuItem("Reopen Last Closed Tab", action: #selector(reopenClosedTabAction), keyEquivalent: "T", modifiers: [.command, .shift]))
        fileMenu.addItem(makeMenuItem("Open File…", action: #selector(openFileAction), keyEquivalent: "o"))
        fileMenu.addItem(makeMenuItem("Open Location…", action: #selector(focusAddressBarAction), keyEquivalent: "l"))
        fileMenu.addItem(.separator())

        fileMenu.addItem(makeMenuItem("Close Tab", action: #selector(closeTabAction), keyEquivalent: "w"))
        fileMenu.addItem(makeMenuItem("Close Window", action: #selector(closeWindowAction), keyEquivalent: "W", modifiers: [.command, .shift]))
        fileMenu.addItem(makeMenuItem("Close All Windows", action: #selector(closeAllWindowsAction), keyEquivalent: "W", modifiers: [.command, .option, .shift]))
        fileMenu.addItem(.separator())

        let saveAsItem = makeMenuItem("Save As…", action: #selector(saveAsAction), keyEquivalent: "s")
        self.saveAsMenuItem = saveAsItem
        fileMenu.addItem(saveAsItem)
        let shareItem = makeMenuItem("Share…", action: #selector(sharePageAction), symbol: "square.and.arrow.up")
        self.shareMenuItem = shareItem
        fileMenu.addItem(shareItem)
        fileMenu.addItem(makeMenuItem("Export as PDF…", action: #selector(exportAsPDFAction)))
        fileMenu.addItem(.separator())

        fileMenu.addItem(makeMenuItem("Import Browsing Data from File or Folder…", action: #selector(importFromFileOrFolderAction)))
        fileMenu.addItem(makeMenuItem("Export Bookmarks to HTML…", action: #selector(exportBookmarksHTMLAction)))
        let importBrowserMenuItem = NSMenuItem(title: "Import from Browser", action: nil, keyEquivalent: "")
        let importBrowserMenu = NSMenu(title: "Import from Browser")
        importBrowserMenu.delegate = self
        importBrowserMenuItem.submenu = importBrowserMenu
        self.importFromBrowserSubmenu = importBrowserMenu
        fileMenu.addItem(importBrowserMenuItem)
        fileMenu.addItem(.separator())

        fileMenu.addItem(makeMenuItem("Print…", action: #selector(printPageAction), keyEquivalent: "p", symbol: "printer"))

        fileMenuItem.submenu = fileMenu
        mainMenu.addItem(fileMenuItem)

        // 3. Edit Menu
        let editMenuItem = NSMenuItem()
        let editMenu = NSMenu(title: "Edit")

        editMenu.addItem(makeMenuItem("Undo", action: Selector(("undo:")), keyEquivalent: "z"))
        editMenu.addItem(makeMenuItem("Redo", action: Selector(("redo:")), keyEquivalent: "Z", modifiers: [.command, .shift]))
        editMenu.addItem(.separator())
        editMenu.addItem(makeMenuItem("Cut", action: #selector(NSText.cut(_:)), keyEquivalent: "x"))
        editMenu.addItem(makeMenuItem("Copy", action: #selector(NSText.copy(_:)), keyEquivalent: "c"))
        editMenu.addItem(makeMenuItem("Copy Page Address", action: #selector(copyPageURLAction), keyEquivalent: "C", modifiers: [.command, .shift]))
        editMenu.addItem(makeMenuItem("Paste", action: #selector(NSText.paste(_:)), keyEquivalent: "v"))
        editMenu.addItem(makeMenuItem("Paste and Match Style", action: #selector(NSTextView.pasteAsPlainText(_:)), keyEquivalent: "V", modifiers: [.command, .option, .shift]))
        editMenu.addItem(makeMenuItem("Delete", action: #selector(NSText.delete(_:))))
        editMenu.addItem(makeMenuItem("Select All", action: #selector(NSText.selectAll(_:)), keyEquivalent: "a"))
        editMenu.addItem(.separator())

        let findSubmenuItem = makeMenuItem("Find", action: nil, symbol: "magnifyingglass")
        let findSubmenu = NSMenu(title: "Find")
        findSubmenu.addItem(makeMenuItem("Find…", action: #selector(findOnPageAction), keyEquivalent: "f"))
        findSubmenu.addItem(makeMenuItem("Find Next", action: #selector(findNextAction), keyEquivalent: "g"))
        findSubmenu.addItem(makeMenuItem("Find Previous", action: #selector(findPreviousAction), keyEquivalent: "G", modifiers: [.command, .shift]))
        findSubmenu.addItem(.separator())
        findSubmenu.addItem(makeMenuItem("Search Web…", action: #selector(focusAddressBarAction), keyEquivalent: "f", modifiers: [.command, .option]))
        findSubmenuItem.submenu = findSubmenu
        editMenu.addItem(findSubmenuItem)

        let spellingItem = NSMenuItem(title: "Spelling and Grammar", action: nil, keyEquivalent: "")
        let spellingMenu = NSMenu(title: "Spelling and Grammar")
        spellingMenu.addItem(makeMenuItem("Show Spelling and Grammar", action: #selector(NSText.showGuessPanel(_:)), keyEquivalent: ":"))
        spellingMenu.addItem(makeMenuItem("Check Document Now", action: #selector(NSText.checkSpelling(_:)), keyEquivalent: ";"))
        spellingMenu.addItem(.separator())
        spellingMenu.addItem(makeMenuItem("Check Spelling While Typing", action: #selector(NSTextView.toggleContinuousSpellChecking(_:))))
        spellingMenu.addItem(makeMenuItem("Check Grammar With Spelling", action: #selector(NSTextView.toggleGrammarChecking(_:))))
        spellingMenu.addItem(makeMenuItem("Correct Spelling Automatically", action: #selector(NSTextView.toggleAutomaticSpellingCorrection(_:))))
        spellingItem.submenu = spellingMenu
        editMenu.addItem(spellingItem)

        let substitutionsItem = NSMenuItem(title: "Substitutions", action: nil, keyEquivalent: "")
        let substitutionsMenu = NSMenu(title: "Substitutions")
        substitutionsMenu.addItem(makeMenuItem("Show Substitutions", action: #selector(NSTextView.orderFrontSubstitutionsPanel(_:))))
        substitutionsMenu.addItem(.separator())
        substitutionsMenu.addItem(makeMenuItem("Smart Copy/Paste", action: #selector(NSTextView.toggleSmartInsertDelete(_:))))
        substitutionsMenu.addItem(makeMenuItem("Smart Quotes", action: #selector(NSTextView.toggleAutomaticQuoteSubstitution(_:))))
        substitutionsMenu.addItem(makeMenuItem("Smart Dashes", action: #selector(NSTextView.toggleAutomaticDashSubstitution(_:))))
        substitutionsMenu.addItem(makeMenuItem("Text Replacement", action: #selector(NSTextView.toggleAutomaticTextReplacement(_:))))
        substitutionsItem.submenu = substitutionsMenu
        editMenu.addItem(substitutionsItem)

        let transformItem = NSMenuItem(title: "Transformations", action: nil, keyEquivalent: "")
        let transformMenu = NSMenu(title: "Transformations")
        transformMenu.addItem(makeMenuItem("Make Upper Case", action: #selector(NSResponder.uppercaseWord(_:))))
        transformMenu.addItem(makeMenuItem("Make Lower Case", action: #selector(NSResponder.lowercaseWord(_:))))
        transformMenu.addItem(makeMenuItem("Capitalize", action: #selector(NSResponder.capitalizeWord(_:))))
        transformItem.submenu = transformMenu
        editMenu.addItem(transformItem)

        let speechItem = NSMenuItem(title: "Speech", action: nil, keyEquivalent: "")
        let speechMenu = NSMenu(title: "Speech")
        speechMenu.addItem(makeMenuItem("Start Speaking", action: #selector(NSTextView.startSpeaking(_:))))
        speechMenu.addItem(makeMenuItem("Stop Speaking", action: #selector(NSTextView.stopSpeaking(_:))))
        speechItem.submenu = speechMenu
        editMenu.addItem(speechItem)
        editMenu.addItem(.separator())

        editMenu.addItem(makeMenuItem("AutoFill Settings…", action: #selector(openAutoFillSettingsAction), symbol: "rectangle.and.pencil.and.ellipsis"))

        editMenuItem.submenu = editMenu
        mainMenu.addItem(editMenuItem)

        // 4. View Menu
        let viewMenuItem = NSMenuItem()
        let viewMenu = NSMenu(title: "View")
        viewMenu.delegate = self
        self.viewMenuRef = viewMenu

        viewMenu.addItem(makeMenuItem("Customize Toolbar…", action: #selector(customizeToolbarAction)))
        viewMenu.addItem(.separator())

        let tabLayoutItem = NSMenuItem(title: "Tab Layout", action: nil, keyEquivalent: "")
        let tabLayoutMenu = NSMenu(title: "Tab Layout")
        tabLayoutMenu.delegate = self
        self.tabLayoutSubmenu = tabLayoutMenu
        tabLayoutItem.submenu = tabLayoutMenu
        viewMenu.addItem(tabLayoutItem)
        let favoritesBarItem = makeMenuItem("Show Favorites Bar", action: #selector(toggleFavoritesBarAction), keyEquivalent: "B", modifiers: [.command, .shift])
        self.toggleFavoritesBarMenuItem = favoritesBarItem
        viewMenu.addItem(favoritesBarItem)
        viewMenu.addItem(.separator())

        let sidebarItem = makeMenuItem("Show Sidebar", action: #selector(toggleSidebarAction), keyEquivalent: "L", modifiers: [.command, .shift])
        self.toggleSidebarMenuItem = sidebarItem
        viewMenu.addItem(sidebarItem)
        viewMenu.addItem(makeMenuItem("Show Bookmarks Sidebar", action: #selector(showBookmarksSidebarAction), keyEquivalent: "1", modifiers: [.control, .command]))
        viewMenu.addItem(makeMenuItem("Show Reading List Sidebar", action: #selector(showReadingListSidebarAction), keyEquivalent: "2", modifiers: [.control, .command]))
        viewMenu.addItem(.separator())

        let overviewItem = makeMenuItem("Show Tab Overview", action: #selector(toggleTabOverviewAction), keyEquivalent: "\\", modifiers: [.command, .shift], symbol: "square.grid.2x2")
        self.toggleOverviewMenuItem = overviewItem
        viewMenu.addItem(overviewItem)
        viewMenu.addItem(makeMenuItem("Show Downloads", action: #selector(toggleDownloadsAction), keyEquivalent: "l", modifiers: [.command, .option], symbol: "arrow.down.circle"))
        viewMenu.addItem(.separator())

        viewMenu.addItem(makeMenuItem("Stop", action: #selector(stopOrEscapeAction), keyEquivalent: "."))
        viewMenu.addItem(makeMenuItem("Reload Page", action: #selector(reloadAction), keyEquivalent: "r"))
        viewMenu.addItem(makeMenuItem("Reload Page From Origin", action: #selector(reloadIgnoringCacheAction), keyEquivalent: "r", modifiers: [.command, .option]))
        viewMenu.addItem(.separator())

        viewMenu.addItem(makeMenuItem("Actual Size", action: #selector(zoomResetAction), keyEquivalent: "0"))
        viewMenu.addItem(makeMenuItem("Zoom In", action: #selector(zoomInAction), keyEquivalent: "+"))
        viewMenu.addItem(makeMenuItem("Zoom Out", action: #selector(zoomOutAction), keyEquivalent: "-"))
        viewMenu.addItem(.separator())

        let encodingItem = NSMenuItem(title: "Text Encoding", action: nil, keyEquivalent: "")
        let encodingMenu = NSMenu(title: "Text Encoding")
        encodingMenu.delegate = self
        self.textEncodingSubmenu = encodingMenu
        encodingItem.submenu = encodingMenu
        viewMenu.addItem(encodingItem)
        viewMenu.addItem(.separator())

        viewMenu.addItem(makeMenuItem("Enter Full Screen", action: #selector(NSWindow.toggleFullScreen(_:)), keyEquivalent: "f", modifiers: [.control, .command]))

        viewMenuItem.submenu = viewMenu
        mainMenu.addItem(viewMenuItem)

        // 5. History Menu (dynamically populated via NSMenuDelegate)
        let historyMenuItem = NSMenuItem()
        let historyMenu = NSMenu(title: "History")
        historyMenu.delegate = self
        self.historyMenuRef = historyMenu
        populateHistoryMenu(historyMenu)
        historyMenuItem.submenu = historyMenu
        mainMenu.addItem(historyMenuItem)

        // 6. Bookmarks Menu (dynamically populated via NSMenuDelegate)
        let bookmarksMenuItem = NSMenuItem()
        let bookmarksMenu = NSMenu(title: "Bookmarks")
        bookmarksMenu.delegate = self
        self.bookmarksMenuRef = bookmarksMenu
        populateBookmarksMenu(bookmarksMenu)
        bookmarksMenuItem.submenu = bookmarksMenu
        mainMenu.addItem(bookmarksMenuItem)

        // 7. Extensions Menu
        let extMenuItem = NSMenuItem()
        let extMenu = NSMenu(title: "Extensions")
        extMenu.addItem(makeMenuItem("Chrome Web Store…", action: #selector(openChromeWebStoreAction), symbol: "bag"))
        extMenu.addItem(makeMenuItem("Manage Extensions…", action: #selector(manageExtensionsAction), symbol: "puzzlepiece.extension"))
        extMenu.addItem(makeMenuItem("Describe Extension…", action: #selector(describeExtensionAction), symbol: "wand.and.stars"))
        extMenu.addItem(.separator())
        extMenu.addItem(makeMenuItem("Load Unpacked Extension…", action: #selector(loadUnpackedExtensionAction)))
        extMenu.addItem(makeMenuItem("Install .crx Extension…", action: #selector(installCRXExtensionAction)))
        extMenuItem.submenu = extMenu
        mainMenu.addItem(extMenuItem)

        // 8. Develop Menu (controlled by Settings -> Advanced -> Show features for web developers)
        let devMenuItem = NSMenuItem()
        let devMenu = NSMenu(title: "Develop")
        devMenu.addItem(makeMenuItem("Show Web Inspector", action: #selector(showWebInspectorAction), keyEquivalent: "i", modifiers: [.command, .option]))
        devMenu.addItem(makeMenuItem("Show JavaScript Console", action: #selector(showWebInspectorAction), keyEquivalent: "c", modifiers: [.command, .option]))
        devMenu.addItem(makeMenuItem("Show Page Source", action: #selector(showPageSourceAction), keyEquivalent: "u", modifiers: [.command, .option]))
        devMenu.addItem(.separator())
        devMenu.addItem(makeMenuItem("Service Workers", action: #selector(openServiceWorkersAction)))
        devMenu.addItem(makeMenuItem("Inspect Devices & Targets", action: #selector(openSafariumInspectAction)))
        devMenu.addItem(makeMenuItem("Remote Debugging", action: #selector(openSafariumRemoteDebuggingAction)))
        devMenu.addItem(.separator())
        devMenu.addItem(makeMenuItem("Empty Caches", action: #selector(emptyCachesAction), keyEquivalent: "e", modifiers: [.command, .option]))
        devMenu.addItem(.separator())
        devMenu.addItem(makeMenuItem("Developer Settings…", action: #selector(openDeveloperSettingsAction), symbol: "wrench.and.screwdriver"))
        devMenuItem.submenu = devMenu
        devMenuItem.isHidden = !BrowserSettings.shared.showDeveloperFeatures
        self.developMenuItem = devMenuItem
        mainMenu.addItem(devMenuItem)

        // 9. Window Menu
        let windowMenuItem = NSMenuItem()
        let windowMenu = NSMenu(title: "Window")
        windowMenu.delegate = self
        self.windowMenuRef = windowMenu

        windowMenu.addItem(makeMenuItem("Minimize", action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m"))
        windowMenu.addItem(makeMenuItem("Zoom", action: #selector(NSWindow.performZoom(_:))))
        windowMenu.addItem(.separator())

        let arrangeItem = NSMenuItem(title: "Arrange Tabs By", action: nil, keyEquivalent: "")
        let arrangeMenu = NSMenu(title: "Arrange Tabs By")
        arrangeMenu.addItem(makeMenuItem("Title", action: #selector(arrangeTabsByTitleAction)))
        arrangeMenu.addItem(makeMenuItem("Website", action: #selector(arrangeTabsByWebsiteAction)))
        arrangeItem.submenu = arrangeMenu
        windowMenu.addItem(arrangeItem)

        windowMenu.addItem(makeMenuItem("Show Previous Tab", action: #selector(previousTabAction), keyEquivalent: "\u{19}", modifiers: [.control, .shift]))
        windowMenu.addItem(makeMenuItem("Show Next Tab", action: #selector(nextTabAction), keyEquivalent: "\t", modifiers: [.control]))
        windowMenu.addItem(.separator())

        windowMenu.addItem(makeMenuItem("Duplicate Tab", action: #selector(duplicateTabAction)))
        let moveTabItem = makeMenuItem("Move Tab to New Window", action: #selector(moveTabToNewWindowAction))
        self.moveTabToNewWindowMenuItem = moveTabItem
        windowMenu.addItem(moveTabItem)
        windowMenu.addItem(makeMenuItem("Merge All Windows", action: #selector(NSWindow.mergeAllWindows(_:))))
        windowMenu.addItem(.separator())

        let muteThisItem = makeMenuItem("Mute This Tab", action: #selector(toggleMuteTabAction), symbol: "speaker.slash")
        self.muteTabMenuItem = muteThisItem
        windowMenu.addItem(muteThisItem)
        let muteOthersItem = makeMenuItem("Mute Other Tabs", action: #selector(muteOtherTabsAction), symbol: "speaker.slash")
        self.muteOtherTabsMenuItem = muteOthersItem
        windowMenu.addItem(muteOthersItem)
        windowMenu.addItem(.separator())

        for num in 1...9 {
            let title = (num == 9) ? "Select Last Tab" : "Select Tab \(num)"
            windowMenu.addItem(makeMenuItem(title, action: #selector(selectTabByNumberAction(_:)), keyEquivalent: "\(num)", tag: num - 1))
        }
        windowMenu.addItem(.separator())
        windowMenu.addItem(makeMenuItem("Bring All to Front", action: #selector(NSApplication.arrangeInFront(_:))))

        windowMenuItem.submenu = windowMenu
        mainMenu.addItem(windowMenuItem)

        // 10. Help Menu
        let helpMenuItem = NSMenuItem()
        let helpMenu = NSMenu(title: "Help")
        let helpSettingsItem = makeMenuItem("\(appName) Settings…", action: #selector(openSettingsAction))
        self.helpSettingsMenuItem = helpSettingsItem
        helpMenu.addItem(helpSettingsItem)
        helpMenuItem.submenu = helpMenu
        mainMenu.addItem(helpMenuItem)

        NSApp.mainMenu = mainMenu
        NSApp.windowsMenu = windowMenu
        NSApp.helpMenu = helpMenu
    }

    // MARK: - Dynamic Menu Population

    private func populateHistoryMenu(_ menu: NSMenu) {
        menu.removeAllItems()
        menu.addItem(makeMenuItem("Show All History", action: #selector(openHistoryPageAction), keyEquivalent: "y"))
        menu.addItem(.separator())
        menu.addItem(makeMenuItem("Back", action: #selector(goBackAction), keyEquivalent: "["))
        menu.addItem(makeMenuItem("Forward", action: #selector(goForwardAction), keyEquivalent: "]"))
        menu.addItem(makeMenuItem("Home", action: #selector(goHomeAction), keyEquivalent: "H", modifiers: [.command, .shift]))
        menu.addItem(.separator())

        // Safari: Recently Closed first, then ⇧⌘T reopens whichever closed last (a tab or a whole window).
        let recentClosedMenuItem = NSMenuItem(title: "Recently Closed", action: nil, keyEquivalent: "")
        let closedSub = NSMenu(title: "Recently Closed")
        let closedTabs = activeWindowController?.recentClosedTabsForMenu ?? []
        func menuTitle(_ title: String, _ url: URL) -> String {
            let t = title.trimmingCharacters(in: .whitespacesAndNewlines)
            let label = t.isEmpty ? URLInputNormalizer.displayDomain(for: url) : t
            return label.count > 64 ? String(label.prefix(63)) + "…" : label
        }
        func favicon(_ url: URL) -> NSImage? {
            let icon = FaviconCache.shared.cachedImage(forURLString: url.absoluteString) ?? menuIcon("globe")
            icon?.size = NSSize(width: 16, height: 16)
            return icon
        }
        for (windowIdx, record) in recentlyClosedWindows.enumerated().reversed() {
            guard let first = record.tabs.first else { continue }
            let more = record.tabs.count - 1
            let header = menuTitle(first.title, first.url) + (more > 0 ? " (and \(more) more tab\(more == 1 ? "" : "s"))" : "")
            let item = makeMenuItem(header, action: #selector(reopenClosedWindowAction(_:)), tag: windowIdx)
            item.image = favicon(first.url)
            closedSub.addItem(item)
            if more > 0 {
                for (tabIdx, tab) in record.tabs.enumerated() {
                    let tabItem = makeMenuItem(menuTitle(tab.title, tab.url), action: #selector(reopenTabFromClosedWindowAction(_:)))
                    tabItem.indentationLevel = 1
                    tabItem.representedObject = [windowIdx, tabIdx]
                    tabItem.image = favicon(tab.url)
                    closedSub.addItem(tabItem)
                }
            }
            closedSub.addItem(.separator())
        }
        for (idx, tab) in closedTabs.enumerated() {
            let item = makeMenuItem(menuTitle(tab.title, tab.url), action: #selector(reopenSpecificClosedTabAction(_:)), tag: idx)
            item.image = favicon(tab.url)
            closedSub.addItem(item)
        }
        if closedSub.items.last?.isSeparatorItem == true { closedSub.removeItem(at: closedSub.items.count - 1) }
        if closedSub.items.isEmpty {
            let none = NSMenuItem(title: "No Recently Closed Tabs", action: nil, keyEquivalent: "")
            none.isEnabled = false
            closedSub.addItem(none)
        }
        recentClosedMenuItem.submenu = closedSub
        self.recentlyClosedSubmenu = closedSub
        menu.addItem(recentClosedMenuItem)

        let reopenTitle = lastClosedWasWindow ? "Reopen Last Closed Window" : "Reopen Last Closed Tab"
        let reopenItem = makeMenuItem(reopenTitle, action: #selector(reopenClosedTabAction), keyEquivalent: "T", modifiers: [.command, .shift])
        reopenItem.isEnabled = lastClosedWasWindow || (activeWindowController?.hasRecentlyClosedTabs ?? false)
        menu.addItem(reopenItem)

        let recentHistory = Array(AssetLoader.shared.browsingHistory().prefix(15))
        if !recentHistory.isEmpty {
            menu.addItem(.separator())
            for entry in recentHistory {
                let rawTitle = entry.title.trimmingCharacters(in: .whitespacesAndNewlines)
                let title = rawTitle.isEmpty ? URLInputNormalizer.displayDomain(for: URL(string: entry.url)) : rawTitle
                let truncated = title.count > 56 ? String(title.prefix(55)) + "…" : title
                let item = makeMenuItem(truncated, action: #selector(openMenuURLAction(_:)))
                item.representedObject = entry.url
                let icon = FaviconCache.shared.cachedImage(forURLString: entry.url) ?? menuIcon("globe")
                icon?.size = NSSize(width: 16, height: 16)
                item.image = icon
                menu.addItem(item)
            }
        }

        menu.addItem(.separator())
        menu.addItem(makeMenuItem("Clear History…", action: #selector(clearHistoryAction)))
        menu.addItem(makeMenuItem("Clear All Data…", action: #selector(clearAllDataAction)))
    }

    private func populateBookmarksMenu(_ menu: NSMenu) {
        menu.removeAllItems()
        menu.addItem(makeMenuItem("Show Start Page", action: #selector(showStartPageAction), symbol: "square.grid.3x3"))
        menu.addItem(.separator())
        menu.addItem(makeMenuItem("Show Bookmarks", action: #selector(showBookmarksSidebarAction), keyEquivalent: "b", modifiers: [.command, .option]))
        menu.addItem(.separator())
        menu.addItem(makeMenuItem("Add Bookmark…", action: #selector(bookmarkPageAction), keyEquivalent: "d"))
        let addAllItem = makeMenuItem("Add Bookmarks for Open Tabs…", action: #selector(bookmarkAllTabsAction))
        addAllItem.isEnabled = (activeWindowController?.openTabCount ?? 0) > 0
        menu.addItem(addAllItem)
        menu.addItem(.separator())
        menu.addItem(makeMenuItem("Add to Reading List", action: #selector(addToReadingListAction), keyEquivalent: "D", modifiers: [.command, .shift]))
        let addAllRLItem = makeMenuItem("Add Open Tabs to Reading List", action: #selector(addOpenTabsToReadingListAction))
        addAllRLItem.isEnabled = (activeWindowController?.openTabCount ?? 0) > 1
        menu.addItem(addAllRLItem)
        menu.addItem(.separator())

        let favorites = AssetLoader.shared.favorites()
        let favItem = makeMenuItem("Favorites", action: nil, symbol: "star")
        let favMenu = NSMenu(title: "Favorites")
        if favorites.isEmpty {
            let empty = NSMenuItem(title: "No Favorites", action: nil, keyEquivalent: "")
            empty.isEnabled = false
            favMenu.addItem(empty)
        } else {
            for entry in favorites {
                let title = entry.title.count > 56 ? String(entry.title.prefix(55)) + "…" : entry.title
                let item = makeMenuItem(title, action: #selector(openMenuURLAction(_:)))
                item.representedObject = entry.url
                let icon = FaviconCache.shared.cachedImage(forURLString: entry.url) ?? menuIcon("globe")
                icon?.size = NSSize(width: 16, height: 16)
                item.image = icon
                favMenu.addItem(item)
            }
        }
        favItem.submenu = favMenu
        self.favoritesSubmenu = favMenu
        menu.addItem(favItem)

        for entry in favorites.prefix(12) {
            let title = entry.title.count > 56 ? String(entry.title.prefix(55)) + "…" : entry.title
            let item = makeMenuItem(title, action: #selector(openMenuURLAction(_:)))
            item.representedObject = entry.url
            let icon = FaviconCache.shared.cachedImage(forURLString: entry.url) ?? menuIcon("globe")
            icon?.size = NSSize(width: 16, height: 16)
            item.image = icon
            menu.addItem(item)
        }
    }

    // MARK: - NSMenuDelegate

    func menuNeedsUpdate(_ menu: NSMenu) {
        if menu === appMenuRef {
            if let host = activeWindowController?.activeHostDisplayName, !host.isEmpty {
                settingsForDomainMenuItem?.title = "Settings for \(host)…"
                settingsForDomainMenuItem?.isEnabled = true
            } else {
                settingsForDomainMenuItem?.title = "Settings for This Website…"
                settingsForDomainMenuItem?.isEnabled = false
            }
            return
        }

        if menu === fileMenuRef {
            saveAsMenuItem?.isEnabled = activeWindowController?.canSaveActiveTab ?? false
            shareMenuItem?.isEnabled = activeWindowController?.canShareActiveTab ?? false
            return
        }

        if menu === viewMenuRef {
            let sidebarOpen = activeWindowController?.isSidebarCurrentlyOpen ?? false
            toggleSidebarMenuItem?.title = sidebarOpen ? "Hide Sidebar" : "Show Sidebar"
            toggleFavoritesBarMenuItem?.title = BrowserSettings.shared.showFavoritesBar ? "Hide Favorites Bar" : "Show Favorites Bar"
            let overviewOpen = activeWindowController?.isTabOverviewCurrentlyOpen ?? false
            toggleOverviewMenuItem?.title = overviewOpen ? "Hide Tab Overview" : "Show Tab Overview"
            return
        }

        if menu === tabLayoutSubmenu {
            menu.removeAllItems()
            let current = BrowserSettings.shared.tabLayout
            let layouts: [(id: String, title: String)] = [
                ("compact", "Compact"),
                ("separate", "Separate"),
                ("vertical", "Vertical")
            ]
            for layout in layouts {
                let item = makeMenuItem(layout.title, action: #selector(selectTabLayoutAction(_:)))
                item.representedObject = layout.id
                item.state = (current == layout.id) ? .on : .off
                menu.addItem(item)
            }
            return
        }

        if menu === textEncodingSubmenu {
            menu.removeAllItems()
            let currentIdx = BrowserSettings.shared.int(BrowserSettings.Key.defaultEncoding, default: 0)
            for (idx, name) in BrowserSettings.encodingNames.enumerated() {
                let item = makeMenuItem(name, action: #selector(selectTextEncodingAction(_:)), tag: idx)
                item.state = (idx == currentIdx) ? .on : .off
                menu.addItem(item)
            }
            return
        }

        if menu === historyMenuRef {
            populateHistoryMenu(menu)
            return
        }

        if menu === bookmarksMenuRef {
            populateBookmarksMenu(menu)
            return
        }

        if menu === windowMenuRef {
            let muted = activeWindowController?.isActiveTabMuted ?? false
            muteTabMenuItem?.title = muted ? "Unmute This Tab" : "Mute This Tab"
            muteTabMenuItem?.image = menuIcon(muted ? "speaker.wave.2" : "speaker.slash")
            let tabCount = activeWindowController?.openTabCount ?? 0
            muteOtherTabsMenuItem?.isEnabled = tabCount > 1
            moveTabToNewWindowMenuItem?.isEnabled = tabCount > 1
            return
        }

        if menu === importFromBrowserSubmenu {
            menu.removeAllItems()
            let browsers = BrowserDataImporter.shared.detectInstalledBrowsers()
            if browsers.isEmpty {
                let empty = NSMenuItem(title: "No Supported Browsers Installed", action: nil, keyEquivalent: "")
                empty.isEnabled = false
                menu.addItem(empty)
                return
            }
            for kind in browsers {
                let item = NSMenuItem(
                    title: "\(kind.rawValue)…",
                    action: #selector(importFromSpecificBrowserAction(_:)),
                    keyEquivalent: ""
                )
                item.representedObject = kind.rawValue
                item.image = kind.appIcon(size: 16)
                menu.addItem(item)
            }
        }
    }

    // MARK: - Menu Actions

    @objc private func newWindowAction() {
        dismissAllExtensionPopovers(restoreParentKey: false)
        let target = BrowserSettings.shared.resolvedNewWindowURL(activeTabURL: activeWindowController?.activeWebPageURLString.flatMap { URL(string: $0) })
        openNewWindow(url: target, isPrivate: false)
    }

    @objc private func newPrivateWindowAction() {
        dismissAllExtensionPopovers(restoreParentKey: false)
        openNewWindow(url: URL(string: "safarium://start"), isPrivate: true)
    }

    @objc private func closeWindowAction() {
        dismissAllExtensionPopovers(restoreParentKey: false)
        resolvedActiveWindowController?.window?.performClose(nil)
    }

    @objc private func closeAllWindowsAction() {
        dismissAllExtensionPopovers(restoreParentKey: false)
        for wc in Array(windowControllers) {
            wc.window?.performClose(nil)
        }
    }

    @objc private func newTabAction() {
        dismissAllExtensionPopovers()
        if resolvedActiveWindowController?.isPrivacyLocked == true { return }
        if let ctrl = activeWindowController {
            let target = BrowserSettings.shared.resolvedNewTabURL(activeTabURL: ctrl.activeWebPageURLString.flatMap { URL(string: $0) })
            ctrl.createNewTab(url: target, activate: true)
        } else {
            let target = BrowserSettings.shared.resolvedNewWindowURL(activeTabURL: nil)
            openNewWindow(url: target, isPrivate: false)
        }
    }

    @objc private func reopenClosedTabAction() {
        dismissAllExtensionPopovers()
        if resolvedActiveWindowController?.isPrivacyLocked == true { return }
        if lastClosedWasWindow || activeWindowController == nil {
            reopenClosedWindow(at: recentlyClosedWindows.count - 1)
        } else {
            activeWindowController?.reopenLastClosedTab()
        }
    }

    @objc private func reopenClosedWindowAction(_ sender: NSMenuItem) {
        dismissAllExtensionPopovers()
        reopenClosedWindow(at: sender.tag)
    }

    @objc private func reopenTabFromClosedWindowAction(_ sender: NSMenuItem) {
        dismissAllExtensionPopovers()
        guard let pair = sender.representedObject as? [Int], pair.count == 2,
              recentlyClosedWindows.indices.contains(pair[0]) else { return }
        let record = recentlyClosedWindows[pair[0]]
        guard record.tabs.indices.contains(pair[1]) else { return }
        let tab = record.tabs[pair[1]]
        var remaining = record.tabs
        remaining.remove(at: pair[1])
        if remaining.isEmpty {
            recentlyClosedWindows.remove(at: pair[0])
        } else {
            recentlyClosedWindows[pair[0]] = ClosedWindowRecord(tabs: remaining, frame: record.frame, closedAt: record.closedAt)
        }
        if let controller = activeWindowController {
            controller.createNewTab(url: tab.url, activate: true)
            controller.window?.makeKeyAndOrderFront(nil)
        } else {
            openNewWindow(url: tab.url)
        }
    }

    @objc private func reopenSpecificClosedTabAction(_ sender: NSMenuItem) {
        dismissAllExtensionPopovers()
        activeWindowController?.reopenClosedTab(atReversedIndex: sender.tag)
    }

    @objc private func openFileAction() {
        dismissAllExtensionPopovers()
        let target = activeWindowController ?? openNewWindow()
        target?.openLocalFileDialog()
    }

    @objc private func focusAddressBarAction() {
        dismissAllExtensionPopovers()
        activeWindowController?.focusAddressBar()
    }

    @objc private func closeTabAction() {
        dismissAllExtensionPopovers()
        if let keyWin = NSApp.keyWindow,
           !windowControllers.contains(where: { $0.window === keyWin }) {
            keyWin.performClose(nil)
            return
        }
        activeWindowController?.closeActiveTab()
    }

    @objc private func saveAsAction() {
        dismissAllExtensionPopovers()
        activeWindowController?.saveActiveTab()
    }

    @objc private func sharePageAction() {
        activeWindowController?.shareActivePageFromMenu()
    }

    @objc private func exportAsPDFAction() {
        activeWindowController?.exportActiveTabAsPDF()
    }

    @objc private func printPageAction() {
        activeWindowController?.printActiveTab()
    }

    @objc private func toggleFavoritesBarAction() {
        BrowserSettings.shared.showFavoritesBar.toggle()
    }

    @objc private func toggleSidebarAction() {
        activeWindowController?.toggleSidebar()
    }

    @objc private func showBookmarksSidebarAction() {
        activeWindowController?.showBookmarksSidebar()
    }

    @objc private func showReadingListSidebarAction() {
        activeWindowController?.showReadingListSidebar()
    }

    @objc private func toggleTabOverviewAction() {
        activeWindowController?.toggleTabOverview()
    }

    @objc private func selectTabLayoutAction(_ sender: NSMenuItem) {
        guard let layoutID = sender.representedObject as? String else { return }
        BrowserSettings.shared.set(layoutID, forKey: BrowserSettings.Key.tabLayout)
    }

    @objc private func selectTextEncodingAction(_ sender: NSMenuItem) {
        BrowserSettings.shared.set(sender.tag, forKey: BrowserSettings.Key.defaultEncoding)
        activeWindowController?.reloadActiveTab()
    }

    @objc private func reloadAction() {
        activeWindowController?.reloadActiveTab()
    }

    @objc private func reloadIgnoringCacheAction() {
        activeWindowController?.reloadActiveTabIgnoringCache()
    }

    @objc private func copyPageURLAction() {
        activeWindowController?.copyCurrentPageURL()
    }

    @objc private func findOnPageAction() {
        activeWindowController?.showFindBar()
    }

    @objc private func findNextAction() {
        activeWindowController?.findNextMatch()
    }

    @objc private func findPreviousAction() {
        activeWindowController?.findPreviousMatch()
    }

    @objc private func toggleDownloadsAction() {
        activeWindowController?.toggleDownloadsPopover()
    }

    @objc private func goHomeAction() {
        activeWindowController?.goToHomepage()
    }

    @objc private func showStartPageAction() {
        activeWindowController?.showStartPageInActiveTab()
    }

    @objc private func bookmarkPageAction() {
        activeWindowController?.bookmarkCurrentPage()
    }

    @objc private func bookmarkAllTabsAction() {
        activeWindowController?.bookmarkAllOpenTabs()
    }

    @objc private func addToReadingListAction() {
        activeWindowController?.addCurrentPageToReadingList()
    }

    @objc private func addOpenTabsToReadingListAction() {
        activeWindowController?.addOpenTabsToReadingList()
    }

    @objc private func openMenuURLAction(_ sender: NSMenuItem) {
        guard let urlStr = sender.representedObject as? String,
              let url = URL(string: urlStr) else { return }
        let target = activeWindowController ?? openNewWindow()
        target?.openURLInActiveOrNewTab(url, newTab: false)
    }

    @objc private func openHistoryPageAction() {
        let target = activeWindowController ?? openNewWindow()
        target?.openHistoryPage()
    }

    @objc private func clearHistoryAction() {
        ClearHistorySheetController.present(over: activeWindowController?.window) { [weak self] range in
            AssetLoader.shared.clearHistory(range: range)
            self?.engine?.clearWebsiteData { _ in }
        }
    }

    @MainActor @objc private func clearAllDataAction() {
        presentClearAllDataConfirmation(over: activeWindowController?.window)
    }

    @MainActor
    func presentClearAllDataConfirmation(over hostWindow: NSWindow?) {
        let alert = NSAlert()
        alert.alertStyle = .critical
        alert.messageText = "Clear All Data and Reset Profile?"
        let appName = BrowserSettings.shared.effectiveAppDisplayName
        alert.informativeText = "This permanently erases the entire \(appName) profile—cookies, website data, browsing history, bookmarks, favorites, extensions, caches, and all settings—then relaunches \(appName) cleanly. This cannot be undone."
        let clearBtn = alert.addButton(withTitle: "Clear All Data & Relaunch")
        if #available(macOS 11.0, *) {
            clearBtn.hasDestructiveAction = true
        }
        alert.addButton(withTitle: "Cancel")

        let handleResponse: (NSApplication.ModalResponse) -> Void = { [weak self] resp in
            guard let self, resp == .alertFirstButtonReturn else { return }
            self.wipeEntireProfileAndRelaunch()
        }

        if let hostWindow {
            alert.beginSheetModal(for: hostWindow, completionHandler: handleResponse)
        } else {
            handleResponse(alert.runModal())
        }
    }

    @MainActor
    private func wipeEntireProfileAndRelaunch() {
        isWipingAllData = true

        // 1. Close all windows & shut down Chromium so all SQLite/LevelDB file handles release cleanly.
        privacyReportWindowController?.close()
        PrivacyReportStore.shared.closeForReset()
        settingsWindowController?.close()
        importWindowController?.close()
        let controllers = windowControllers
        windowControllers.removeAll()
        for wc in controllers {
            wc.window?.orderOut(nil)
            wc.close()
        }
        NotifyMeService.shared.stop()
        engine?.shutdown()
        engine = nil

        // 2. Wipe ~/Library/Application Support/Safarium and all Safarium caches.
        let fm = FileManager.default
        let home = URL(fileURLWithPath: NSHomeDirectory(), isDirectory: true)
        let appSupportRoot = fm.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
            ?? home.appendingPathComponent("Library/Application Support", isDirectory: true)
        let cachesRoot = fm.urls(for: .cachesDirectory, in: .userDomainMask).first
            ?? home.appendingPathComponent("Library/Caches", isDirectory: true)
        let bundleID = Bundle.main.bundleIdentifier ?? "com.safarium.browser"

        let dirsToDelete: [URL] = [
            appSupportRoot.appendingPathComponent("Safarium", isDirectory: true),
            cachesRoot.appendingPathComponent("Safarium", isDirectory: true),
            cachesRoot.appendingPathComponent(bundleID, isDirectory: true)
        ]
        for dir in dirsToDelete {
            if fm.fileExists(atPath: dir.path) {
                try? fm.removeItem(at: dir)
            }
        }

        // 3. Wipe UserDefaults persistent domain for Safarium so all preferences & favorites reset.
        UserDefaults.standard.removePersistentDomain(forName: bundleID)
        UserDefaults.standard.synchronize()
        CFPreferencesAppSynchronize(bundleID as CFString)

        // 4. Relaunch Safarium.app cleanly after exit and terminate immediately without rewriting state.
        let bundlePath = Bundle.main.bundlePath
        if bundlePath.hasSuffix(".app") {
            let task = Process()
            task.executableURL = URL(fileURLWithPath: "/bin/sh")
            task.arguments = ["-c", "sleep 0.4; open -n \"$1\"", "_", bundlePath]
            try? task.run()
        }
        _exit(0)
    }

    @objc private func stopOrEscapeAction() {
        activeWindowController?.handleEscapeOrStop()
    }

    @objc private func zoomInAction() {
        activeWindowController?.zoomInActiveTab()
    }

    @objc private func zoomOutAction() {
        activeWindowController?.zoomOutActiveTab()
    }

    @objc private func zoomResetAction() {
        activeWindowController?.resetZoomActiveTab()
    }

    @objc private func customizeToolbarAction() {
        activeWindowController?.toggleCustomizeToolbarSheet()
    }

    @objc private func goBackAction() {
        activeWindowController?.navigateBack()
    }

    @objc private func goForwardAction() {
        activeWindowController?.navigateForward()
    }

    @objc private func previousTabAction() {
        activeWindowController?.cyclePreviousTab()
    }

    @objc private func nextTabAction() {
        activeWindowController?.cycleNextTab()
    }

    @objc private func duplicateTabAction() {
        activeWindowController?.duplicateActiveTab()
    }

    @objc private func moveTabToNewWindowAction() {
        activeWindowController?.moveActiveTabToNewWindow()
    }

    @objc private func arrangeTabsByTitleAction() {
        activeWindowController?.arrangeTabsByTitle()
    }

    @objc private func arrangeTabsByWebsiteAction() {
        activeWindowController?.arrangeTabsByWebsite()
    }

    @objc private func toggleMuteTabAction() {
        activeWindowController?.toggleMuteActiveTab()
    }

    @objc private func muteOtherTabsAction() {
        activeWindowController?.muteOtherTabs()
    }

    @objc private func selectTabByNumberAction(_ sender: NSMenuItem) {
        dismissAllExtensionPopovers()
        guard BrowserSettings.shared.cmdNumberSwitchesTabs else { return }
        activeWindowController?.selectTabShortcut(tag: sender.tag)
    }

    @objc private func showWebInspectorAction() {
        activeWindowController?.showDevToolsForActiveTab()
    }

    @objc private func showPageSourceAction() {
        activeWindowController?.viewSourceOfActiveTab()
    }

    @objc private func openSafariumInspectAction() {
        let target = activeWindowController ?? openNewWindow()
        target?.createNewTab(url: InspectPageURL.rootURL, activate: true)
    }

    @objc private func openSafariumRemoteDebuggingAction() {
        let target = activeWindowController ?? openNewWindow()
        target?.createNewTab(url: InspectPageURL.remoteDebuggingURL, activate: true)
    }

    func relaunchApplication() {
        let bundleURL = Bundle.main.bundleURL
        let task = Process()
        task.executableURL = URL(fileURLWithPath: "/usr/bin/open")
        task.arguments = ["-n", bundleURL.path]
        try? task.run()
        NSApp.terminate(nil)
    }

    @objc private func openServiceWorkersAction() {
        let target = activeWindowController ?? openNewWindow()
        target?.createNewTab(url: InspectPageSection.serviceWorkers.canonicalURL, activate: true)
    }

    @objc private func emptyCachesAction() {
        engine?.clearWebsiteData { _ in }
    }

    func showSettingsWindow(
        pane: SafariSettingsWindowController.Pane = .extensions,
        selectingExtensionID: String? = nil
    ) {
        dismissAllExtensionPopovers(restoreParentKey: false)
        guard let engine else { return }
        if settingsWindowController == nil {
            let vc = SafariSettingsWindowController(engine: engine, initialPane: pane)
            vc.onOpenChromeWebStore = { [weak self] in
                guard let self else { return }
                let target = self.activeWindowController ?? self.openNewWindow()
                target?.openChromeWebStore()
                target?.window?.makeKeyAndOrderFront(nil)
            }
            vc.onLoadUnpackedExtension = { [weak self] in
                guard let self else { return }
                let target = self.activeWindowController ?? self.openNewWindow()
                target?.promptLoadUnpackedExtension()
            }
            vc.onInstallCRXExtension = { [weak self] in
                guard let self else { return }
                let target = self.activeWindowController ?? self.openNewWindow()
                target?.promptInstallCRXExtension()
            }
            vc.onDescribeExtension = { [weak self] in self?.describeExtensionAction() }
            vc.onEditDescribedExtension = { [weak self] item in
                guard let self else { return }
                let target = self.aiWindowControllers.first(where: { !$0.isPrivate }) ?? self.openNewWindow()
                target?.window?.makeKeyAndOrderFront(nil)
                target?.showDescribedExtensionEditor(for: item)
            }
            vc.onExtensionsChanged = { [weak self] in
                guard let self else { return }
                for wc in self.windowControllers {
                    wc.refreshExtensionsForActiveTab()
                }
            }
            vc.activePageURLProvider = { [weak self] in
                guard let active = self?.activeWindowController, !active.isPrivate else { return nil }
                return active.activeWebPageURLString
            }
            vc.openWebsitesProvider = { [weak self] in
                guard let self else { return [] }
                var seen = Set<String>()
                var out: [(host: String, favicon: NSImage?)] = []
                for wc in self.windowControllers where !wc.isPrivate {
                    for entry in wc.openWebsitesSummary() where seen.insert(entry.host).inserted {
                        out.append(entry)
                    }
                }
                return out
            }
            vc.onOpenURL = { [weak self] url in
                guard let self else { return }
                let target = self.activeWindowController ?? self.openNewWindow()
                target?.createNewTab(url: url, activate: true)
                target?.window?.makeKeyAndOrderFront(nil)
            }
            vc.onOpenPrivacyReport = { [weak self] in
                self?.openPrivacyReportAction()
            }
            self.settingsWindowController = vc
        }
        settingsWindowController?.show(pane: pane, selectingExtensionID: selectingExtensionID)
    }

    @objc private func openSettingsAction() {
        showSettingsWindow(pane: .general)
    }

    @objc private func openPrivacySettingsAction() {
        showSettingsWindow(pane: .privacy)
    }

    @objc func openPrivacyReportAction() {
        if privacyReportWindowController == nil {
            let ctrl = PrivacyReportWindowController(store: .shared)
            ctrl.onOpenPrivacySettings = { [weak self] in
                self?.openPrivacySettingsAction()
            }
            ctrl.onClearReport = {
                PrivacyReportStore.shared.clearAll()
            }
            self.privacyReportWindowController = ctrl
        }
        privacyReportWindowController?.showReport()
    }

    @objc private func openWebsiteSettingsAction() {
        showSettingsWindow(pane: .websites)
    }

    @objc private func openAutoFillSettingsAction() {
        showSettingsWindow(pane: .autoFill)
    }

    @objc private func openDeveloperSettingsAction() {
        showSettingsWindow(pane: .developer)
    }

    @objc private func openChromeWebStoreAction() {
        activeWindowController?.openChromeWebStore()
    }

    @objc private func manageExtensionsAction() {
        showSettingsWindow(pane: .extensions)
    }

    @objc private func describeExtensionAction() {
        let target = aiWindowControllers.first(where: { !$0.isPrivate }) ?? openNewWindow()
        target?.window?.makeKeyAndOrderFront(nil)
        target?.showDescribeExtension()
    }

    @objc private func loadUnpackedExtensionAction() {
        activeWindowController?.promptLoadUnpackedExtension()
    }

    @objc private func installCRXExtensionAction() {
        activeWindowController?.promptInstallCRXExtension()
    }

    @objc private func importFromSpecificBrowserAction(_ sender: NSMenuItem) {
        guard let raw = sender.representedObject as? String,
              let browser = SupportedBrowserKind(rawValue: raw) else { return }
        presentImportSheet(for: browser)
    }

    @objc private func importFromFileOrFolderAction() {
        let panel = NSOpenPanel()
        panel.title = "Import Browsing Data"
        panel.prompt = "Import"
        panel.allowedContentTypes = [.html]
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        let handler: (NSApplication.ModalResponse) -> Void = { response in
            guard response == .OK, let url = panel.url else { return }
            let parsed = BrowserDataImporter.shared.parseNetscapeBookmarksHTML(at: url)
            _ = AssetLoader.shared.mergeImportedFavorites(parsed, prepend: false)
        }
        if let win = activeWindowController?.window {
            panel.beginSheetModal(for: win, completionHandler: handler)
        } else {
            handler(panel.runModal())
        }
    }

    /// Serializes bookmarks as a Netscape bookmark file (the format Chrome/Safari/Firefox import).
    /// Titles escape `&`, `<`, `>`; HREF values escape `&` and `"`.
    static func netscapeBookmarksHTML(for entries: [AssetLoader.BookmarkEntry]) -> String {
        let appName = BrowserSettings.shared.effectiveAppDisplayName
        var lines: [String] = [
            "<!DOCTYPE NETSCAPE-Bookmark-file-1>",
            "<META HTTP-EQUIV=\"Content-Type\" CONTENT=\"text/html; charset=UTF-8\">",
            "<TITLE>\(appName) Bookmarks</TITLE>",
            "<H1>\(appName) Bookmarks</H1>",
            "<DL><p>"
        ]
        for entry in entries {
            let escTitle = entry.title
                .replacingOccurrences(of: "&", with: "&amp;")
                .replacingOccurrences(of: "<", with: "&lt;")
                .replacingOccurrences(of: ">", with: "&gt;")
            let escURL = entry.url
                .replacingOccurrences(of: "&", with: "&amp;")
                .replacingOccurrences(of: "\"", with: "&quot;")
            lines.append("    <DT><A HREF=\"\(escURL)\">\(escTitle)</A>")
        }
        lines.append("</DL><p>")
        return lines.joined(separator: "\n")
    }

    @objc private func exportBookmarksHTMLAction() {
        let appName = BrowserSettings.shared.effectiveAppDisplayName
        let panel = NSSavePanel()
        panel.title = "Export \(appName) Bookmarks"
        panel.nameFieldStringValue = "\(appName) Bookmarks.html"
        panel.allowedContentTypes = [.html]
        let writeHTML: (NSApplication.ModalResponse) -> Void = { response in
            guard response == .OK, let url = panel.url else { return }
            let html = Self.netscapeBookmarksHTML(for: AssetLoader.shared.favorites())
            try? html.write(to: url, atomically: true, encoding: .utf8)
        }
        if let win = activeWindowController?.window {
            panel.beginSheetModal(for: win, completionHandler: writeHTML)
        } else {
            writeHTML(panel.runModal())
        }
    }

    func presentImportSheet(for browser: SupportedBrowserKind) {
        guard let engine else { return }
        let ctrl = ImportDataWindowController(engine: engine, browser: browser)
        importWindowController = ctrl
        ctrl.presentSheet(on: activeWindowController?.window)
    }
}

// MARK: - Debug hooks for automated checks (SAFARIUM_FREEZE_DEBUG only)

extension AppDelegate {
    /// Drives tab and extension flows from scripts while the app stays in the background:
    ///   SafariumDebugNewTab / SafariumDebugCloseTab / SafariumDebugSelectTab (object: "<index>") / SafariumDebugNavigate (object: URL)
    ///   SafariumDebugOrderWindow (object: "front" | "back")
    ///   SafariumDebugInstallExtension (object: path to a .crx/.zip or an unpacked folder)
    ///   SafariumDebugDumpState -> writes tabs + toolbar extension badges to /tmp/safarium-debug-state.json
    fileprivate func installFreezeDebugTabAndExtensionHooks() {
        let center = DistributedNotificationCenter.default()
        if ProcessInfo.processInfo.environment["SAFARIUM_SCROLL_DEBUG"] == nil {
            // (The scroll-debug block registers these two already.) "front" lifts the window above other apps without
            // activating it: Chromium stops painting occluded windows, which would make recordings show blank pages.
            center.addObserver(forName: Notification.Name("SafariumDebugOrderWindow"), object: nil, queue: .main) { [weak self] note in
                guard let window = self?.activeWindowController?.window else { return }
                if (note.object as? String) == "back" { window.orderBack(nil) } else { window.orderFrontRegardless() }
            }
            center.addObserver(forName: Notification.Name("SafariumDebugNewTab"), object: nil, queue: .main) { [weak self] _ in
                _ = self?.activeWindowController?.createNewTab(url: nil, activate: true)
            }
        }
        center.addObserver(forName: Notification.Name("SafariumDebugNavigate"), object: nil, queue: .main) { [weak self] note in
            guard let url = note.object as? String else { return }
            self?.activeWindowController?.debugNavigateActiveTab(to: url)
        }
        center.addObserver(forName: Notification.Name("SafariumDebugNewBackgroundTab"), object: nil, queue: .main) { [weak self] note in
            let url = (note.object as? String).flatMap { URL(string: $0) }
            _ = self?.activeWindowController?.createNewTab(url: url, activate: false)
        }
        center.addObserver(forName: Notification.Name("SafariumDebugCloseTab"), object: nil, queue: .main) { [weak self] _ in
            self?.activeWindowController?.debugCloseActiveTab()
        }
        center.addObserver(forName: Notification.Name("SafariumDebugSelectTab"), object: nil, queue: .main) { [weak self] note in
            guard let idx = Int((note.object as? String) ?? "") else { return }
            self?.activeWindowController?.selectTab(at: idx)
        }
        center.addObserver(forName: Notification.Name("SafariumDebugOverviewSelectTab"), object: nil, queue: .main) { [weak self] note in
            guard let idx = Int((note.object as? String) ?? "") else { return }
            self?.activeWindowController?.debugOverviewSelectTab(at: idx)
        }
        center.addObserver(forName: Notification.Name("SafariumDebugInstallExtension"), object: nil, queue: .main) { [weak self] note in
            guard let self, let engine = self.engine, let path = note.object as? String else { return }
            var isDir: ObjCBool = false
            if FileManager.default.fileExists(atPath: path, isDirectory: &isDir), isDir.boolValue {
                engine.loadUnpackedExtension(atPath: path) { ok in NSLog("[Safarium] debug install %@ ok=%d", path, ok) }
            } else {
                engine.installExtensionFromCRX(atPath: path) { ok, err in
                    NSLog("[Safarium] debug install %@ ok=%d err=%@", path, ok, err ?? "")
                }
            }
        }
        center.addObserver(forName: Notification.Name("SafariumDebugDumpState"), object: nil, queue: .main) { [weak self] _ in
            guard let self, let engine = self.engine else { return }
            let exts: [[String: Any]] = engine.installedExtensions().map {
                ["id": $0.id, "name": $0.name, "version": $0.version, "badge": $0.badgeText ?? "", "path": $0.installPath, "enabled": $0.enabled]
            }
            let state: [String: Any] = ["tabs": self.activeWindowController?.debugTabSummary() ?? [], "extensions": exts]
            if let data = try? JSONSerialization.data(withJSONObject: state, options: [.prettyPrinted, .sortedKeys]) {
                try? data.write(to: URL(fileURLWithPath: "/tmp/safarium-debug-state.json"))
            }
        }
        center.addObserver(forName: Notification.Name("SafariumDebugShowPopover"), object: nil, queue: .main) { [weak self] note in
            let spec = (note.object as? String) ?? "light:git"
            self?.activeWindowController?.debugShowPopover(spec: spec)
        }
        center.addObserver(forName: Notification.Name("SafariumDebugHoverActiveTab"), object: nil, queue: .main) { [weak self] note in
            let on = (note.object as? String) != "0"
            self?.activeWindowController?.debugSetActivePillHovered(on)
        }
        center.addObserver(forName: Notification.Name("SafariumDebugRunJS"), object: nil, queue: .main) { [weak self] note in
            guard let js = note.object as? String else { return }
            self?.activeWindowController?.debugRunJS(js)
        }
        center.addObserver(forName: Notification.Name("SafariumDebugRefreshFrame"), object: nil, queue: .main) { [weak self] _ in
            self?.activeWindowController?.debugRefreshCurrentFrame()
        }
        center.addObserver(forName: Notification.Name("SafariumDebugNewPrivateWindow"), object: nil, queue: .main) { [weak self] _ in
            self?.openNewWindow(url: nil, isPrivate: true)
        }
        center.addObserver(forName: Notification.Name("SafariumDebugOpenExtensionPopup"), object: nil, queue: .main) { [weak self] note in
            guard let extID = note.object as? String else { return }
            let target = self?.windowControllers.last(where: { $0.isPrivate }) ?? self?.activeWindowController
            target?.debugOpenExtensionPopup(extensionID: extID)
        }
    }
}
