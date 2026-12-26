import XCTest
import AppKit
import CryptoKit
@testable import Safarium

/// Every test class in this target MUST inherit from `HermeticTestCase`.
///
/// Safarium persists history / bookmarks / favicons under `~/Library/...`. To make sure the suite never
/// reads or writes the real user profile, the first test to run redirects the Foundation home directory
/// (`CFFIXED_USER_HOME`) to a throw-away directory. `testSandboxGuard` (see SandboxGuardTests) fails the whole
/// run loudly if a test class bypasses this base class.
class HermeticTestCase: XCTestCase {
    /// Give each build its own output directory when comparing UI renders.
    static let screenshotDirectory: String = {
        if let path = ProcessInfo.processInfo.environment["SAFARIUM_TEST_SHOTS_DIR"], !path.isEmpty { return path }
        return NSTemporaryDirectory() + "SafariumTestShots"
    }()

    static let sandboxRoot: URL = {
        let root = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
            .appendingPathComponent("SafariumTests-\(ProcessInfo.processInfo.processIdentifier)", isDirectory: true)
        let fm = FileManager.default
        try? fm.removeItem(at: root)
        // Sweep sandboxes left by earlier runs whose process is gone (each run otherwise leaves one behind).
        let tmp = URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
        for name in (try? fm.contentsOfDirectory(atPath: tmp.path)) ?? [] where name.hasPrefix("SafariumTests-") {
            guard let pid = Int32(name.dropFirst("SafariumTests-".count)), pid != getpid(),
                  kill(pid, 0) != 0, errno == ESRCH else { continue }
            try? fm.removeItem(at: tmp.appendingPathComponent(name))
        }
        for sub in ["Library/Application Support", "Library/Caches", "Downloads", "Desktop", "Documents", "Prefs"] {
            try? fm.createDirectory(at: root.appendingPathComponent(sub), withIntermediateDirectories: true)
        }
        setenv("CFFIXED_USER_HOME", root.path, 1)
        return root
    }()

    static func installSandbox() {
        _ = sandboxRoot
        MotionPreference.overrideForTesting = false
        // The vault key normally lives in the real login Keychain; tests must never touch it.
    }

    override class func setUp() {
        installSandbox()
        super.setUp()
    }

    override func setUp() {
        super.setUp()
        Self.installSandbox()
        precondition(NSHomeDirectory().hasPrefix(Self.sandboxRoot.path), "tests must never touch the real home directory")
    }
}

/// Spin the main run loop (lets AppKit animations / async blocks run in tests).
@MainActor
func spinRunLoop(_ seconds: TimeInterval = 0.05) {
    RunLoop.main.run(until: Date().addingTimeInterval(seconds))
}

/// Weak reference holder used by leak tests.
final class WeakBox { weak var value: AnyObject?; init(_ v: AnyObject) { value = v } }
