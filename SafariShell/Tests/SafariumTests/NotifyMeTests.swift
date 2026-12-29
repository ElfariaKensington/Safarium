import AppKit
import XCTest
@testable import Safarium

final class NotifyMeTests: HermeticTestCase {
    private var calendar: Calendar {
        var calendar = Calendar(identifier: .gregorian)
        calendar.timeZone = TimeZone(identifier: "America/New_York")!
        return calendar
    }

    private func date(_ year: Int, _ month: Int, _ day: Int, _ hour: Int = 0, _ minute: Int = 0) -> Date {
        calendar.date(from: DateComponents(year: year, month: month, day: day, hour: hour, minute: minute))!
    }

    func testScheduleKeepsItsCadenceAfterMissedChecks() {
        let schedule = NotifyMeSchedule(interval: 2, unit: .minutes, hour: 0, minute: 0)
        let start = date(2026, 12, 3, 10)
        XCTAssertEqual(schedule.nextCheck(after: date(2026, 12, 3, 10, 9), startingAt: start), date(2026, 12, 3, 10, 10))
    }

    func testDailyScheduleKeepsItsLocalTimeAcrossDaylightSaving() {
        let schedule = NotifyMeSchedule(interval: 1, unit: .days, hour: 9, minute: 30)
        let start = date(2026, 3, 7, 10)
        XCTAssertEqual(schedule.nextCheck(after: start, startingAt: start, calendar: calendar), date(2026, 3, 8, 9, 30))
    }

    func testMonthlyScheduleReturnsToOriginalDayAfterShortMonth() {
        let schedule = NotifyMeSchedule(interval: 1, unit: .months, hour: 12, minute: 0)
        let start = date(2026, 1, 31)
        let february = date(2026, 2, 28, 12)
        XCTAssertEqual(schedule.nextCheck(after: start, startingAt: start, calendar: calendar), february)
        XCTAssertEqual(schedule.nextCheck(after: february, startingAt: start, calendar: calendar), date(2026, 3, 31, 12))
    }

    func testTextConditionOnlyNotifiesWhenItBecomesTrue() {
        var task = makeTask(operation: .equals, text: "Available")
        XCTAssertEqual(task.evaluation(of: .init(text: "Unavailable", language: "en"))?.notify, false)
        XCTAssertEqual(task.evaluation(of: .init(text: "Available", language: "en"))?.notify, true)
        task.wasMatching = true
        XCTAssertEqual(task.evaluation(of: .init(text: "Available", language: "en"))?.notify, false)
        let reset = task.evaluation(of: .init(text: "Unavailable", language: "en"))
        XCTAssertEqual(reset?.notify, false)
        task.wasMatching = reset?.matching ?? true
        XCTAssertEqual(task.evaluation(of: .init(text: "Available", language: "en"))?.notify, true)
    }

    func testChangeConditionUsesLastSuccessfullyReadValue() {
        var task = makeTask(operation: .changes)
        let first = NotifyMeSample(text: "Friday", language: "en")
        let second = NotifyMeSample(text: "Saturday", language: "en")
        task.previousDigest = first.digest
        XCTAssertEqual(task.evaluation(of: first)?.notify, false)
        XCTAssertEqual(task.evaluation(of: second)?.notify, true)
        task.previousDigest = second.digest
        XCTAssertEqual(task.evaluation(of: second)?.notify, false)
    }

    func testNumericConditionReadsLocalizedValueAndSkipsAmbiguousContent() {
        let condition = NotifyMeCondition(operation: .below, text: nil, number: 1_300)
        let price = NotifyMeSample(text: "1.249,50 €", language: "de-DE")
        XCTAssertEqual(condition.matches(price, previousDigest: ""), true)
        let twoPrices = NotifyMeSample(text: "1.249,50 € (was 1.399,00 €)", language: "de-DE")
        XCTAssertNil(condition.matches(twoPrices, previousDigest: ""))
        XCTAssertNil(condition.matches(.init(text: "Checking availability…", language: "en"), previousDigest: ""))
    }

    func testTaskRoundTripKeepsTheMatchStateAndSchedule() throws {
        var task = makeTask(operation: .equals, text: "Available")
        task.wasMatching = true
        let data = try JSONEncoder().encode(task)
        let oldFormat = try XCTUnwrap(JSONSerialization.jsonObject(with: data) as? [String: Any])
        XCTAssertNil(oldFormat["aiDestination"])
        let restored = try JSONDecoder().decode(NotifyMeTask.self, from: data)
        XCTAssertTrue(restored.isValid)
        XCTAssertEqual(restored, task)
    }

    @MainActor
    func testOneReminderPerPageKeepsOtherPagesAndRetiresLegacyDuplicates() throws {
        let file = Self.sandboxRoot.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: file) }
        let first = makeTask(operation: .contains, text: "Ready")
        let duplicate = makeTask(operation: .changes)
        let other = makeTask(operation: .changes, url: URL(string: "https://example.com/tickets?show=2")!)
        let original = try JSONEncoder().encode([first, duplicate, other])
        try original.write(to: file)
        let service = NotifyMeService(storageURL: file)
        XCTAssertEqual(service.task(for: first.url), first)
        XCTAssertEqual(service.task(for: other.url), other)
        XCTAssertEqual(try Data(contentsOf: file), original)
        XCTAssertThrowsError(try service.delete(duplicate))
        try service.delete(other)
        let remaining = try JSONDecoder().decode([NotifyMeTask].self, from: Data(contentsOf: file))
        XCTAssertEqual(remaining, [first, duplicate])
        let reloaded = NotifyMeService(storageURL: file)
        XCTAssertEqual(reloaded.task(for: first.url), first)
        try reloaded.delete(first)
        XCTAssertNil(NotifyMeService(storageURL: file).task(for: first.url))
        XCTAssertThrowsError(try reloaded.delete(first))
    }

    @MainActor
    func testTrackingLinksShareOneReminderWithoutMergingDifferentPages() throws {
        let file = Self.sandboxRoot.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: file) }
        let first = makeTask(operation: .changes, url: URL(string: "https://example.com/item/?a=1&b=2#offer")!)
        let alias = makeTask(operation: .changes, url: URL(string: "https://example.com/item?b=2&utm_source=mail&a=1#offer")!)
        let other = makeTask(operation: .changes, url: URL(string: "https://example.com/item?a=1&b=3#offer")!)
        let repeated = makeTask(operation: .changes, url: URL(string: "https://example.com/item?a=1&a=2")!)
        let search = makeTask(operation: .changes, url: URL(string: "https://www.google.com/search?q=show+times&client=safari")!)
        try JSONEncoder().encode([first, alias, other, repeated, search]).write(to: file)
        let service = NotifyMeService(storageURL: file)
        XCTAssertEqual(service.task(for: alias.url), first)
        XCTAssertEqual(service.task(for: URL(string: "https://example.com/item?a=1&gclid=123&b=2#offer")), first)
        XCTAssertEqual(service.task(for: URL(string: "https://example.com/item?a=1&b=2&#offer")), first)
        XCTAssertNil(service.task(for: URL(string: "https://example.com/item?a=1&&b=2#offer")))
        XCTAssertEqual(service.task(for: URL(string: "https://www.google.com/search?sei=abc&q=show%20times")), search)
        XCTAssertNil(service.task(for: URL(string: "https://www.google.com/search?q=show+times&start=10")))
        XCTAssertNil(service.task(for: URL(string: "https://example.com/item?a=1&b=2#other")))
        XCTAssertNil(service.task(for: URL(string: "https://example.com/item?a=2&a=1")))
        XCTAssertNil(service.task(for: URL(string: "https://example.com/item?a=1&b=2&client=test#offer")))
        XCTAssertThrowsError(try service.delete(alias))
        try service.delete(first)
        let reopened = NotifyMeService(storageURL: file)
        XCTAssertNil(reopened.task(for: alias.url))
        XCTAssertEqual(reopened.task(for: other.url), other)
        XCTAssertEqual(reopened.task(for: repeated.url), repeated)
    }

    @MainActor
    func testEditingPreservesIdentityAndRejectsStaleWindows() async throws {
        _ = NSApplication.shared
        let file = Self.sandboxRoot.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: file) }
        let first = makeTask(operation: .contains, text: "Ready")
        let other = makeTask(operation: .changes, url: URL(string: "https://example.com/other")!)
        try JSONEncoder().encode([first, other]).write(to: file)
        let service = NotifyMeService(storageURL: file)
        let tab = MockBrowserTab()
        let currentURL = URL(string: "https://example.com/tickets/?utm_source=mail")!
        tab.loadURL(currentURL)
        defer { tab.closeTab() }
        let changed = NotifyMeSchedule(interval: 3, unit: .hours, hour: 0, minute: 0)
        func save(_ task: NotifyMeTask?) async throws -> NotifyMeTask {
            try await service.save(prompt: first.prompt, schedule: changed, on: tab,
                                   url: currentURL, editing: task) { _ in
                XCTFail("A schedule edit must stay local")
                return false
            }
        }
        let edited = try await save(first)
        XCTAssertEqual(edited.id, first.id)
        XCTAssertEqual(edited.schedule, changed)
        XCTAssertEqual(edited.url, currentURL)
        XCTAssertEqual(service.task(for: first.url), edited)
        XCTAssertEqual(service.task(for: currentURL), edited)
        for stale in [nil, first, other] {
            do {
                _ = try await save(stale)
                XCTFail("A stale window replaced a reminder")
            } catch {
                XCTAssertTrue(error.localizedDescription.contains("Reopen Notify Me"))
            }
        }
        XCTAssertThrowsError(try service.delete(first))
        let restored = NotifyMeService(storageURL: file)
        XCTAssertEqual(restored.task(for: first.url), edited)
        XCTAssertEqual(restored.task(for: other.url), other)
        try restored.delete(edited)
        XCTAssertEqual(NotifyMeService(storageURL: file).task(for: other.url), other)
    }

    @MainActor
    func testFailedDeletionCanRetryWithoutLosingReminder() throws {
        let file = Self.sandboxRoot.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: file) }
        let task = makeTask(operation: .changes)
        try JSONEncoder().encode([task]).write(to: file)
        let service = NotifyMeService(storageURL: file)
        try FileManager.default.removeItem(at: file)
        try FileManager.default.createDirectory(at: file, withIntermediateDirectories: false)
        XCTAssertThrowsError(try service.delete(task))
        XCTAssertEqual(service.task(for: task.url), task)
        try FileManager.default.removeItem(at: file)
        try service.delete(task)
        XCTAssertNil(NotifyMeService(storageURL: file).task(for: task.url))
    }

    func testAIConsentAndEvidenceBaselinePersistTogether() throws {
        let original = makeTask(operation: .changes)
        let destination = NotifyMeAIDestination(provider: .local, endpoint: "http://localhost:11434/v1/chat/completions")
        var task = NotifyMeTask(
            id: original.id, url: original.url, prompt: original.prompt, summary: original.summary,
            target: nil, condition: nil, schedule: original.schedule, scheduleStart: original.scheduleStart,
            nextCheck: original.nextCheck, previousDigest: "", wasMatching: false,
            aiDestination: destination, priorEvidence: ["baseline"]
        )
        XCTAssertTrue(task.isValid)
        let data = try JSONEncoder().encode(task)
        XCTAssertEqual(try JSONDecoder().decode(NotifyMeTask.self, from: data), task)
        task.aiDestination = nil
        XCTAssertFalse(task.isValid)
    }

    @MainActor
    func testAIVerdictRequiresGroundedEvidence() {
        let elements = [
            NotifyMePage.Element(id: 3, element: "p", text: "Saturday 19:00", context: "", isNew: false),
            NotifyMePage.Element(id: 8, element: "p", text: "Wheelchair seats available", context: "", isNew: true)
        ]
        XCTAssertEqual(NotifyMePage.verifiedResult(
            from: #"{"status":"met","evidence":[{"id":3,"quote":"Saturday"},{"id":8,"quote":"Wheelchair seats available"}]}"#,
            elements: elements
        ), true)
        XCTAssertEqual(NotifyMePage.verifiedResult(
            from: #"{"status":"unmet","evidence":[{"id":3,"quote":"Saturday"}]}"#, elements: elements
        ), false)
        XCTAssertNil(NotifyMePage.verifiedResult(
            from: #"{"status":"met","evidence":[{"id":8,"quote":"Accessible parking available"}]}"#, elements: elements
        ))
        XCTAssertNil(NotifyMePage.verifiedResult(
            from: #"{"status":"met","evidence":[{"id":7,"quote":"Saturday"}]}"#, elements: elements
        ))
        XCTAssertNil(NotifyMePage.verifiedResult(from: #"{"status":"unknown"}"#, elements: elements))
    }

    // MARK: - Local plans (no AI)

    private func candidate(_ text: String, context: String = "", selector: String) -> NotifyMePage.Candidate {
        .init(target: .init(selector: selector, tag: "p", context: context), text: text, context: context)
    }

    private var shopPage: [NotifyMePage.Candidate] {
        [
            candidate("Wireless Headphones", selector: "#title"),
            candidate("4.5 out of 5 stars", selector: "#rating"),
            candidate("$1,299.99", context: "Price", selector: "#price"),
            candidate("Currently unavailable.", selector: "#availability"),
            candidate("Order status: Processing", selector: "#status")
        ]
    }

    func testQuotedTextNeedsNoAI() throws {
        let appear = try XCTUnwrap(NotifyMeLocalPlan.make(#"Notify me when "Tickets on sale" appears"#, candidates: shopPage))
        XCTAssertEqual(appear.condition, .init(operation: .contains, text: "Tickets on sale", number: nil))
        XCTAssertEqual(appear.scope, .page)
        XCTAssertTrue(appear.isExact)

        let gone = try XCTUnwrap(NotifyMeLocalPlan.make("tell me when ‘Sold out’ disappears", candidates: shopPage))
        XCTAssertEqual(gone.condition, .init(operation: .doesNotContain, text: "Sold out", number: nil))

        // An apostrophe in "doesn't" is not a quote, and a negation inside the quotes is the text itself.
        let inside = try XCTUnwrap(NotifyMeLocalPlan.make(#"when the page shows "not available""#, candidates: shopPage))
        XCTAssertEqual(inside.condition.operation, .contains)
        XCTAssertEqual(inside.condition.text, "not available")
    }

    func testNumericThresholdPicksThePriceElement() throws {
        let plan = try XCTUnwrap(NotifyMeLocalPlan.make("Notify me when the price drops below $999.50", candidates: shopPage))
        XCTAssertEqual(plan.condition, .init(operation: .below, text: nil, number: 999.5))
        XCTAssertEqual(plan.scope, .element(2))
        XCTAssertTrue(plan.isExact)
        XCTAssertEqual(plan.summary, "Notify when the price goes below 999.5.")

        XCTAssertEqual(NotifyMeLocalPlan.make("price is 1.000 or less", candidates: shopPage)?.condition,
                       .init(operation: .atMost, text: nil, number: 1000))
        XCTAssertEqual(NotifyMeLocalPlan.make("when the price falls to 899,90 €", candidates: shopPage)?.condition,
                       .init(operation: .atMost, text: nil, number: 899.9))
        // A threshold whose number is nowhere on the page is not widened into a page-change alert.
        XCTAssertNil(NotifyMeLocalPlan.make("when the temperature goes above 30", candidates: shopPage))
    }

    func testStockAndChangeRequests() throws {
        let stock = try XCTUnwrap(NotifyMeLocalPlan.make("let me know when it's back in stock", candidates: shopPage))
        XCTAssertEqual(stock.condition, .init(operation: .doesNotContain, text: "currently unavailable", number: nil))
        XCTAssertTrue(stock.isExact)

        let page = try XCTUnwrap(NotifyMeLocalPlan.make("Notify me when this page changes", candidates: shopPage))
        XCTAssertEqual(page.scope, .page)
        XCTAssertEqual(page.condition.operation, .changes)
        XCTAssertTrue(page.isExact)

        let status = try XCTUnwrap(NotifyMeLocalPlan.make("when the order status changes", candidates: shopPage))
        XCTAssertEqual(status.scope, .element(4))
        XCTAssertTrue(status.isExact)

        let drop = try XCTUnwrap(NotifyMeLocalPlan.make("tell me if the price drops", candidates: shopPage))
        XCTAssertEqual(drop.scope, .element(2))
        XCTAssertEqual(drop.condition.operation, .changes)
        XCTAssertFalse(drop.isExact)
    }

    func testOnlyUnclearRequestsNeedAI() {
        XCTAssertNil(NotifyMeLocalPlan.make("when a weekend show has accessible seating", candidates: shopPage))
        let mention = NotifyMeLocalPlan.make("when the page mentions Berlin", candidates: shopPage)
        XCTAssertEqual(mention?.condition, .init(operation: .contains, text: "Berlin", number: nil))
        XCTAssertEqual(mention?.isExact, false)
    }

    func testNumberParsingHandlesBothDecimalConventions() {
        XCTAssertEqual(NotifyMeLocalPlan.parseNumber("1,299.99"), 1299.99)
        XCTAssertEqual(NotifyMeLocalPlan.parseNumber("1.299,99"), 1299.99)
        XCTAssertEqual(NotifyMeLocalPlan.parseNumber("12,5"), 12.5)
        XCTAssertEqual(NotifyMeLocalPlan.parseNumber("1,000"), 1000)
        XCTAssertEqual(NotifyMeLocalPlan.parseNumber("1.000.000"), 1_000_000)
    }

    func testOneOffCheckRunsAtItsMomentAndDescribesTheDay() {
        let moment = date(2026, 12, 4, 19, 1)
        let schedule = NotifyMeSchedule(interval: 1, unit: .days, hour: 19, minute: 1, onceAt: moment)
        XCTAssertTrue(schedule.isOneOff)
        XCTAssertEqual(schedule.nextCheck(after: date(2026, 12, 3, 8), startingAt: date(2026, 12, 3), calendar: calendar), moment)
        XCTAssertTrue(schedule.summary(relativeTo: date(2026, 12, 3, 8), calendar: calendar).hasPrefix("Check once tomorrow at approximately"))
        XCTAssertTrue(schedule.summary(relativeTo: date(2026, 12, 4, 8), calendar: calendar).hasPrefix("Check once today at approximately"))
        XCTAssertTrue(schedule.summary(relativeTo: date(2026, 11, 20), calendar: calendar).hasPrefix("Check once on "))
    }

    func testOneOffCheckReportsAConditionThatAlreadyHeld() {
        var task = makeTask(operation: .equals, text: "Available",
                            schedule: NotifyMeSchedule(interval: 1, unit: .days, hour: 9, minute: 0, onceAt: date(2026, 12, 5, 9)))
        task.wasMatching = true
        XCTAssertEqual(task.evaluation(of: .init(text: "Available", language: "en"))?.notify, true)
        XCTAssertEqual(task.evaluation(of: .init(text: "Sold out", language: "en"))?.notify, false)
    }

    func testRepeatingAlertsSavedBeforeOneOffChecksStillLoad() throws {
        let task = makeTask(operation: .equals, text: "Available")
        var json = try XCTUnwrap(JSONSerialization.jsonObject(with: JSONEncoder().encode(task)) as? [String: Any])
        var schedule = try XCTUnwrap(json["schedule"] as? [String: Any])
        XCTAssertNil(schedule["onceAt"])
        schedule.removeValue(forKey: "onceAt")
        json["schedule"] = schedule
        let restored = try JSONDecoder().decode(NotifyMeTask.self, from: JSONSerialization.data(withJSONObject: json))
        XCTAssertFalse(restored.schedule.isOneOff)
        XCTAssertEqual(restored, task)

        let oneOff = makeTask(operation: .contains, text: "x",
                              schedule: NotifyMeSchedule(interval: 1, unit: .days, hour: 9, minute: 0, onceAt: date(2026, 12, 5, 9)))
        XCTAssertEqual(try JSONDecoder().decode(NotifyMeTask.self, from: JSONEncoder().encode(oneOff)), oneOff)
    }

    private func makeTask(operation: NotifyMeCondition.Operation, text: String? = nil,
                          url: URL = URL(string: "https://example.com/tickets")!,
                          schedule: NotifyMeSchedule = NotifyMeSchedule(interval: 1, unit: .hours, hour: 0, minute: 0)) -> NotifyMeTask {
        let start = date(2026, 12, 3)
        return NotifyMeTask(
            id: UUID(), url: url, prompt: "Watch tickets",
            summary: "Watch ticket sales", target: .init(selector: "#status", tag: "p", context: ""),
            condition: .init(operation: operation, text: text, number: nil), schedule: schedule,
            scheduleStart: start, nextCheck: schedule.nextCheck(after: start, startingAt: start),
            previousDigest: "", wasMatching: false
        )
    }
}
