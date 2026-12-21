import AppKit
import AVFoundation
import CoreBluetooth
import CoreLocation
import UserNotifications

// Both macOS shells run this sequence in the browser process only.
@MainActor
struct FirstLaunchPermissions {
    enum Step: String, CaseIterable {
        case microphone, camera, location, notifications, bluetooth, screenRecording, accessibility, fullDisk
    }

    private static let key = "Safarium.firstLaunchPermissions.completed"
    private static var started = false

    static func start() {
        guard !started, Bundle.main.bundleURL.pathExtension == "app",
              NSClassFromString("XCTestCase") == nil else { return }
        started = true
        Task { await run(defaults: .standard, request: request) }
    }

    static func run(defaults: UserDefaults, request: (Step) async -> Bool) async {
        var completed = Set(defaults.stringArray(forKey: key) ?? [])
        for step in Step.allCases where !completed.contains(step.rawValue) {
            guard !Task.isCancelled, await request(step) else { return }
            completed.insert(step.rawValue)
            defaults.set(completed.sorted(), forKey: key)
        }
    }

    private static func readyWindow() async -> NSWindow? {
        while !Task.isCancelled {
            // Allow the previous system dialog to resign before showing another.
            do { try await Task.sleep(nanoseconds: 350_000_000) } catch { return nil }
            if NSApp.isActive, let window = NSApp.keyWindow, window.isVisible,
               window.isMainWindow, window.sheetParent == nil, window.attachedSheet == nil {
                return window
            }
        }
        return nil
    }

    private static func request(_ step: Step) async -> Bool {
        guard let window = await readyWindow() else { return false }
        switch step {
        case .microphone, .camera:
            let type: AVMediaType = step == .microphone ? .audio : .video
            if AVCaptureDevice.authorizationStatus(for: type) == .notDetermined {
                _ = await AVCaptureDevice.requestAccess(for: type)
            }
        case .location:
            let manager = CLLocationManager()
            if manager.authorizationStatus == .notDetermined {
                manager.requestWhenInUseAuthorization()
                await waitForDecision { manager.authorizationStatus != .notDetermined }
            }
        case .notifications:
            let center = UNUserNotificationCenter.current()
            if await center.notificationSettings().authorizationStatus == .notDetermined {
                do { _ = try await center.requestAuthorization(options: [.alert, .sound]) }
                catch { NSLog("Notification authorization unavailable: %@", error.localizedDescription) }
            }
        case .bluetooth:
            if CBManager.authorization == .notDetermined {
                let delegate = BluetoothAuthorization()
                let manager = CBCentralManager(delegate: delegate, queue: .main,
                    options: [CBCentralManagerOptionShowPowerAlertKey: false])
                await waitForDecision { CBManager.authorization != .notDetermined || manager.state == .unsupported }
                withExtendedLifetime(delegate) {}
            }
        case .screenRecording:
            if !CGPreflightScreenCaptureAccess() { _ = CGRequestScreenCaptureAccess() }
        case .accessibility:
            if !AXIsProcessTrusted() {
                await offerSettings(window, "Accessibility", "Privacy_Accessibility",
                    "Optional. Accessibility lets the download animation locate the Downloads folder in the Dock. Downloads also work without it.")
            }
        case .fullDisk:
            await offerSettings(window, "Full Disk Access", "Privacy_AllFiles",
                "Optional. To import protected browser history and bookmarks, enable this app in Full Disk Access. This gives the app broad access to files on your Mac.")
        }
        return !Task.isCancelled
    }

    private static func waitForDecision(_ resolved: () -> Bool) async {
        // Unsupported hardware and managed services may never report a transition.
        for _ in 0..<120 {
            if resolved() || Task.isCancelled { return }
            do { try await Task.sleep(nanoseconds: 250_000_000) } catch { return }
        }
    }

    private static func offerSettings(_ window: NSWindow, _ title: String, _ pane: String, _ reason: String) async {
        let alert = NSAlert()
        alert.messageText = title
        alert.informativeText = reason
        alert.addButton(withTitle: "Open System Settings")
        alert.addButton(withTitle: "Skip").keyEquivalent = "\u{1b}"
        if await alert.beginSheetModal(for: window) == .alertFirstButtonReturn,
           let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?" + pane) {
            NSWorkspace.shared.open(url)
        }
    }
}

private final class BluetoothAuthorization: NSObject, CBCentralManagerDelegate {
    func centralManagerDidUpdateState(_ central: CBCentralManager) {}
}

@MainActor @_cdecl("SafariumStartFirstLaunchPermissions")
public func startFirstLaunchPermissions() { FirstLaunchPermissions.start() }
