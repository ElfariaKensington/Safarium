import XCTest
import AppKit
@testable import Safarium

/// Hermetic unit and layout tests for Safari's native biometric scanner widget (`SafariBiometricScannerView`),
/// and the Private Browsing lock overlay.
final class BiometricScannerUITests: HermeticTestCase {

    private final class StubEvaluator: BiometricAuthEvaluating {
        var canEvaluateBiometricsOrWatch: Bool = true
        var canEvaluateDeviceOwnerAuth: Bool = true
        var embeddedView: NSView? = NSView(frame: NSRect(x: 0, y: 0, width: 42, height: 42))
        var outcomes: [BiometricEvaluationOutcome] = [.matched]
        var calls: [(reason: String, fallback: Bool)] = []
        var invalidated: Int = 0

        func makeEmbeddedAuthView(controlSize: NSControl.ControlSize) -> NSView? {
            embeddedView
        }

        func evaluate(reason: String, allowPasswordFallback: Bool, completion: @escaping (BiometricEvaluationOutcome) -> Void) {
            calls.append((reason, allowPasswordFallback))
            let next = outcomes.isEmpty ? .matched : outcomes.removeFirst()
            completion(next)
        }

        func invalidate() {
            invalidated += 1
        }
    }

    override func setUp() {
        super.setUp()
        _ = NSApplication.shared
    }

    func testScannerStateTransitionsAndAccessibility() {
        let scanner = SafariBiometricScannerView(frame: NSRect(x: 0, y: 0, width: 240, height: 76))
        scanner.layoutSubtreeIfNeeded()
        XCTAssertEqual(scanner.state, .idle)
        XCTAssertEqual(scanner.accessibilityRole(), .button)
        XCTAssertEqual(scanner.accessibilityLabel(), "Continue with Touch ID")

        scanner.setState(.scanning, animated: false)
        XCTAssertEqual(scanner.state, .scanning)
        XCTAssertEqual(scanner.accessibilityLabel(), "Continue with Touch ID")

        scanner.setState(.failed("Mismatch"), animated: false)
        XCTAssertEqual(scanner.state, .failed("Mismatch"))
        XCTAssertTrue(scanner.accessibilityLabel()?.contains("Try Touch ID Again") == true)

        scanner.setState(.fallbackPassword, animated: false)
        XCTAssertEqual(scanner.state, .fallbackPassword)

        scanner.setState(.matched, animated: false)
        XCTAssertEqual(scanner.state, .matched)
        XCTAssertEqual(scanner.accessibilityLabel(), "Authenticated")

        var activations = 0
        scanner.onActivateScanner = { activations += 1 }
        XCTAssertTrue(scanner.accessibilityPerformPress())
        XCTAssertEqual(activations, 1)
    }

    func testPrivateBrowsingBiometricOverlayUnlockFlow() {
        let overlay = PrivateWindowLockOverlayView(frame: NSRect(x: 0, y: 0, width: 900, height: 640))
        let stub = StubEvaluator()
        stub.outcomes = [.failed(message: "Try again"), .matched]
        overlay.authenticatorFactory = { stub }

        var didUnlock = false
        overlay.beginBiometricUnlock(reason: "Unlock Private Browsing") {
            didUnlock = true
        }
        XCTAssertFalse(didUnlock)
        XCTAssertEqual(overlay.scannerView.state, .failed("Try again"))

        overlay.beginBiometricUnlock(reason: "Unlock Private Browsing") {
            didUnlock = true
        }
        XCTAssertTrue(didUnlock)
        XCTAssertEqual(overlay.scannerView.state, .matched)

        overlay.resetScannerState()
        XCTAssertEqual(overlay.scannerView.state, .idle)
    }

    func testPrivateBrowsingLockOverlayPasswordModeAndUnlock() {
        let overlay = PrivateWindowLockOverlayView(frame: NSRect(x: 0, y: 0, width: 1168, height: 914))
        overlay.layoutSubtreeIfNeeded()

        XCTAssertEqual(overlay.mode, .biometric)
        XCTAssertFalse(overlay.usePasswordButton.isHidden)
        XCTAssertTrue(overlay.passwordField.isHidden)

        let stub = StubEvaluator()
        stub.canEvaluateBiometricsOrWatch = false
        stub.canEvaluateDeviceOwnerAuth = true
        overlay.authenticatorFactory = { stub }

        var unlockedCount = 0
        overlay.passwordVerifier = { $0 == "valid-secret" }
        overlay.beginBiometricUnlock(reason: "Unlock Private Browsing") {
            unlockedCount += 1
        }

        // Without biometrics available, beginBiometricUnlock switches directly to inline password entry.
        XCTAssertEqual(overlay.mode, .password)
        XCTAssertTrue(overlay.usePasswordButton.isHidden)
        XCTAssertFalse(overlay.passwordField.isHidden)

        // Wrong password must keep overlay locked.
        overlay.passwordField.stringValue = "wrong-secret"
        overlay.submitInlinePassword()
        XCTAssertEqual(unlockedCount, 0)

        // Correct password unlocks immediately.
        overlay.passwordField.stringValue = "valid-secret"
        overlay.submitInlinePassword()
        XCTAssertEqual(unlockedCount, 1)

        // Switching back to biometric mode hides the inline field and restores the pill button.
        overlay.switchToBiometricMode()
        XCTAssertEqual(overlay.mode, .biometric)
        XCTAssertFalse(overlay.usePasswordButton.isHidden)
        XCTAssertTrue(overlay.passwordField.isHidden)

        overlay.switchToPasswordMode(focusField: false)
        XCTAssertEqual(overlay.mode, .password)
        XCTAssertTrue(overlay.usePasswordButton.isHidden)
        XCTAssertFalse(overlay.passwordField.isHidden)
    }
    /// With no biometrics and no device-owner auth, the overlay must stay locked and ask for the password.
    func testPrivateLockFailsClosedWhenNoAuthenticationAvailable() {
        let overlay = PrivateWindowLockOverlayView(frame: NSRect(x: 0, y: 0, width: 900, height: 640))
        let stub = StubEvaluator()
        stub.canEvaluateBiometricsOrWatch = false
        stub.canEvaluateDeviceOwnerAuth = false
        overlay.authenticatorFactory = { stub }
        overlay.passwordVerifier = { $0 == "valid-secret" }

        var unlocked = 0
        overlay.beginBiometricUnlock(reason: "unlock Private Browsing") { unlocked += 1 }
        XCTAssertEqual(unlocked, 0)
        XCTAssertEqual(overlay.mode, .password)
        XCTAssertTrue(stub.calls.isEmpty)

        overlay.passwordField.stringValue = "valid-secret"
        overlay.submitInlinePassword()
        XCTAssertEqual(unlocked, 1)
    }

    /// The inline password unlocks even when no biometric attempt was made first.
    func testPrivateLockPasswordWorksWithoutPriorBiometricAttempt() {
        let overlay = PrivateWindowLockOverlayView(frame: NSRect(x: 0, y: 0, width: 900, height: 640))
        overlay.passwordVerifier = { $0 == "valid-secret" }
        var unlocked = 0
        overlay.armUnlock { unlocked += 1 }
        overlay.switchToPasswordMode(focusField: false)
        overlay.passwordField.stringValue = "valid-secret"
        overlay.submitInlinePassword()
        XCTAssertEqual(unlocked, 1)
    }

    /// A biometric result that arrives after the evaluation was cancelled must not unlock.
    func testPrivateLockIgnoresStaleBiometricResult() {
        final class DeferredEvaluator: BiometricAuthEvaluating {
            var canEvaluateBiometricsOrWatch: Bool { true }
            var canEvaluateDeviceOwnerAuth: Bool { true }
            var pending: ((BiometricEvaluationOutcome) -> Void)?
            func makeEmbeddedAuthView(controlSize: NSControl.ControlSize) -> NSView? { nil }
            func evaluate(reason: String, allowPasswordFallback: Bool,
                          completion: @escaping (BiometricEvaluationOutcome) -> Void) { pending = completion }
            func invalidate() {}
        }
        let overlay = PrivateWindowLockOverlayView(frame: NSRect(x: 0, y: 0, width: 900, height: 640))
        let stub = DeferredEvaluator()
        overlay.authenticatorFactory = { stub }
        var unlocked = 0
        overlay.beginBiometricUnlock(reason: "unlock Private Browsing") { unlocked += 1 }
        overlay.cancelPendingAuthentication()
        stub.pending?(.matched)
        XCTAssertEqual(unlocked, 0)
    }
}
