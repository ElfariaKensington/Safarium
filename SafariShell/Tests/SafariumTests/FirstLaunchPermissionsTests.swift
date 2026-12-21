import XCTest
@testable import Safarium

final class FirstLaunchPermissionsTests: HermeticTestCase {
    @MainActor func testSequenceResumesWithoutRepeatingCompletedRequests() async throws {
        let suite = "firstLaunch.tests." + UUID().uuidString
        let defaults = try XCTUnwrap(UserDefaults(suiteName: suite))
        defer { defaults.removePersistentDomain(forName: suite) }
        typealias Step = FirstLaunchPermissions.Step
        var requests: [Step] = []
        await FirstLaunchPermissions.run(defaults: defaults) { step in
            requests.append(step)
            return step != .location
        }
        XCTAssertEqual(requests, [.microphone, .camera, .location])
        requests.removeAll()
        await FirstLaunchPermissions.run(defaults: defaults) { requests.append($0); return true }
        XCTAssertEqual(requests, [.location, .notifications, .bluetooth, .screenRecording, .accessibility, .fullDisk])
        await FirstLaunchPermissions.run(defaults: defaults) { _ in XCTFail("Unexpected second prompt"); return false }
    }
}
