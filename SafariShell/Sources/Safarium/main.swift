import AppKit
import ObjectiveC

@main
struct SafariumMain {
    static func main() {
        IsolatedProfile.installIfRequested()

        // Disable macOS heuristic AutoFill popovers (Contacts/OTP/form bubbles) app-wide before AppKit/CEF init.
        UserDefaults.standard.register(defaults: ["NSAutoFillHeuristicControllerEnabled": false])

        // Install Chromium CrAppProtocol hooks on NSApplication before running the event loop.
        ChromiumRuntimeBootstrap.installHooksIfAvailable()

        let app = NSApplication.shared
        app.setActivationPolicy(.regular)
        let delegate = AppDelegate()
        app.delegate = delegate
        app.run()
    }
}

/// `SAFARIUM_USER_DATA_DIR` runs (scripts, automated checks, side-by-side test instances) used to isolate only the
/// Chromium profile: the shell still read and wrote the user's real defaults (open-tab session, window frames,
/// settings) and `~/Library/Application Support/Safarium` (history, privacy report, AI gate files). A test instance
/// restored the user's tabs, wrote test URLs into their history, and on quit could replace their saved session.
/// Here every shell-side store is moved under the given profile directory before anything reads it.
enum IsolatedProfile {
    private static var defaults: UserDefaults?

    static func installIfRequested() {
        guard let dir = ProcessInfo.processInfo.environment["SAFARIUM_USER_DATA_DIR"], !dir.isEmpty else { return }
        let root = URL(fileURLWithPath: dir, isDirectory: true).standardizedFileURL
        let home = root.appendingPathComponent("ShellHome", isDirectory: true)
        try? FileManager.default.createDirectory(at: home, withIntermediateDirectories: true)
        // Application Support / Caches lookups resolve under the isolated home (must happen before first use).
        if ProcessInfo.processInfo.environment["CFFIXED_USER_HOME"] == nil {
            setenv("CFFIXED_USER_HOME", home.path, 1)
        }
        // Short AI gate dir: a Unix socket path must fit sockaddr_un.sun_path (104 bytes).
        if ProcessInfo.processInfo.environment["SAFARIUM_AI_DIR"] == nil {
            setenv("SAFARIUM_AI_DIR", root.appendingPathComponent("AI", isDirectory: true).path, 1)
        }
        // cfprefsd ignores CFFIXED_USER_HOME, so route +[NSUserDefaults standardUserDefaults] (Swift and ObjC++
        // callers alike) to a plist stored with the profile.
        guard let suite = UserDefaults(suiteName: home.appendingPathComponent("SafariumDefaults").path),
              let method = class_getClassMethod(UserDefaults.self, NSSelectorFromString("standardUserDefaults")) else { return }
        defaults = suite
        let block: @convention(block) (AnyObject) -> UserDefaults = { _ in IsolatedProfile.defaults! }
        method_setImplementation(method, imp_implementationWithBlock(block))
        NSLog("[Safarium] Isolated profile: shell state under %@", home.path)
    }
}
