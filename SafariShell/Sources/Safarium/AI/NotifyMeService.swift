import AppKit
import UserNotifications

@MainActor
final class NotifyMeService: NSObject, UNUserNotificationCenterDelegate {
    static let shared = NotifyMeService()
    static let tasksDidChange = Notification.Name("Safarium.NotifyMe.TasksDidChange")

    private let storageURL: URL
    private var tasks: [NotifyMeTask] = []
    // Older releases allowed several reminders on a page. Keep their data on
    // disk while the first reminder exists, but never schedule them separately.
    private var legacyDuplicates: [UUID: [NotifyMeTask]] = [:]
    private var storageError: Error?
    private weak var engine: BrowserEngine?
    private var timer: Timer?
    private var checkTask: Task<Void, Never>?
    private var checkingTaskID: UUID?
    private var checkingTab: BrowserTabEngine?
    private var permissionTask: Task<Void, Never>?
    private(set) var permissionError: String?
    /// One line per check and delivery in ~/Library/Logs/Safarium/NotifyMe.log (kept under 256 KB), so an alert that
    /// stayed silent can be explained afterwards. `SAFARIUM_NOTIFY_DEBUG=1` also echoes it to stderr.
    private static let logURL = URL.libraryDirectory.appending(path: "Logs/Safarium/NotifyMe.log")
    private static func log(_ message: @autoclosure () -> String) {
        let line = "\(Date.now.formatted(.iso8601)) \(message())\n"
        if ProcessInfo.processInfo.environment["SAFARIUM_NOTIFY_DEBUG"] == "1" {
            FileHandle.standardError.write(Data("[Notify Me] \(line)".utf8))
        }
        let fm = FileManager.default
        try? fm.createDirectory(at: logURL.deletingLastPathComponent(), withIntermediateDirectories: true)
        if let size = try? fm.attributesOfItem(atPath: logURL.path)[.size] as? Int, size > 256 * 1024 {
            try? fm.removeItem(at: logURL)
        }
        if let handle = try? FileHandle(forWritingTo: logURL) {
            handle.seekToEndOfFile()
            handle.write(Data(line.utf8))
            try? handle.close()
        } else {
            try? Data(line.utf8).write(to: logURL)
        }
    }
    private static var permissionDenied: String {
        "Allow \(BrowserSettings.shared.effectiveAppDisplayName) notifications in System Settings → Notifications."
    }

    init(storageURL: URL = URL.applicationSupportDirectory.appending(path: "Safarium/NotifyMe.json")) {
        self.storageURL = storageURL
        super.init()
        do {
            let data = try Data(contentsOf: storageURL)
            let saved = try JSONDecoder().decode([NotifyMeTask].self, from: data)
            guard saved.allSatisfy(\.isValid), Set(saved.map(\.id)).count == saved.count else {
                throw CocoaError(.fileReadCorruptFile)
            }
            var firstByPage: [NotifyMeTask.PageKey: UUID] = [:]
            for task in saved {
                let page = NotifyMeTask.PageKey(task.url)
                if let first = firstByPage[page] {
                    legacyDuplicates[first, default: []].append(task)
                } else {
                    firstByPage[page] = task.id
                    tasks.append(task)
                }
            }
        } catch let error as CocoaError where error.code == .fileReadNoSuchFile {
            // A new profile has no scheduled notifications.
        } catch {
            storageError = error
            NSLog("[Notify Me] Could not load saved notifications: %@", error.localizedDescription)
        }
    }

    func start(with engine: BrowserEngine) {
        guard engine.isRealChromium else { return }
        self.engine = engine
        if Bundle.main.bundleURL.pathExtension == "app" {
            UNUserNotificationCenter.current().delegate = self
        }
        refreshNotificationPermission()
        armTimer()
    }

    func stop() {
        engine = nil
        timer?.invalidate()
        timer = nil
        checkTask?.cancel()
        permissionTask?.cancel()
        permissionTask = nil
        checkingTab?.closeTab()
        checkingTab = nil
    }

    func task(for url: URL?) -> NotifyMeTask? {
        guard let url = NotifyMeTask.pageURL(url) else { return nil }
        let page = NotifyMeTask.PageKey(url)
        return tasks.first { NotifyMeTask.PageKey($0.url) == page }
    }

    // Another window can change the reminder during analysis. A background
    // check can also advance the cadence without invalidating the editor.
    private func currentTask(for url: URL, editing existing: NotifyMeTask?) throws -> NotifyMeTask? {
        let current = task(for: url)
        guard current?.id == existing?.id, current?.url == existing?.url,
              current?.prompt == existing?.prompt, current?.schedule == existing?.schedule,
              current?.summary == existing?.summary, current?.condition == existing?.condition,
              current?.target == existing?.target,
              current?.aiDestination == existing?.aiDestination else {
            throw DescribedExtensionError.message("The reminder for this page changed. Reopen Notify Me and try again.")
        }
        return current
    }

    func save(prompt: String, schedule: NotifyMeSchedule, on tab: BrowserTabEngine, url: URL,
              editing existing: NotifyMeTask?,
              authorizeAI: (NotifyMeAIDestination) async -> Bool) async throws -> NotifyMeTask {
        guard NotifyMeTask.pageURL(url) != nil, tab.currentURL == url else { throw NotifyMePage.targetNotFound }
        _ = try currentTask(for: url, editing: existing)
        guard schedule.isValid else {
            throw DescribedExtensionError.message("Choose a valid interval and time, then try again.")
        }
        if let onceAt = schedule.onceAt, onceAt <= .now.addingTimeInterval(30),
           !(existing?.schedule == schedule && existing.map { tasks.contains($0) } == true) {
            throw DescribedExtensionError.message("Choose a time in the future for a one-time check.")
        }
        let editID = existing?.id
        let summary: String
        var target: NotifyMeTarget?
        var condition: NotifyMeCondition?
        var baseline = ""
        var initiallyMatching = false
        var destination: NotifyMeAIDestination?
        var evidence: [String]?
        let sameRequest = existing?.prompt == prompt
        if let existing, sameRequest {
            summary = existing.summary
            target = existing.target
            condition = existing.condition
            baseline = existing.previousDigest
            if existing.aiDestination != nil {
                destination = NotifyMeAIDestination.configured.destination
                evidence = existing.priorEvidence
            }
        } else {
            switch try await NotifyMePage.analyze(prompt, on: tab, url: url) {
            case let .automatic(text, element, rule, digest, matching):
                (summary, target, condition, baseline, initiallyMatching) = (text, element, rule, digest, matching)
            case let .review(text, provider, snapshot):
                (summary, destination, evidence) = (text, provider, snapshot)
            }
        }
        if let destination, !sameRequest || destination != existing?.aiDestination {
            try Task.checkCancellation()
            guard await authorizeAI(destination) else { throw CancellationError() }
            guard destination == NotifyMeAIDestination.configured.destination else { throw NotifyMePage.providerChanged }
        }
        try Task.checkCancellation()
        guard tab.currentURL == url else {
            throw DescribedExtensionError.message("This page changed during setup. Return to the page and try again.")
        }

        let current = try currentTask(for: url, editing: existing)
        let samePrompt = current?.prompt == prompt
        let sameSchedule = current?.schedule == schedule
        let now = Date.now
        let start = sameSchedule ? current?.scheduleStart ?? now : now
        let task = NotifyMeTask(
            id: editID ?? UUID(), url: url, prompt: prompt, summary: summary, target: target, condition: condition,
            schedule: schedule, scheduleStart: start,
            nextCheck: sameSchedule ? current?.nextCheck ?? schedule.nextCheck(after: now, startingAt: start)
                : schedule.nextCheck(after: now, startingAt: start),
            previousDigest: samePrompt ? current?.previousDigest ?? baseline : baseline,
            // A condition that already holds at setup alerts only once it stops holding and returns.
            wasMatching: samePrompt ? current?.wasMatching == true : initiallyMatching, aiDestination: destination,
            priorEvidence: samePrompt ? current?.priorEvidence ?? evidence : evidence
        )
        var updated = tasks
        if let index = updated.firstIndex(where: { $0.id == task.id }) {
            updated[index] = task
        } else {
            updated.append(task)
        }
        try store(updated)
        if checkingTaskID == task.id, current != task { checkTask?.cancel() }
        NotificationCenter.default.post(name: Self.tasksDidChange, object: self)
        armTimer()
        refreshNotificationPermission(requestIfNeeded: true)
        return task
    }

    func delete(_ task: NotifyMeTask) throws {
        _ = try currentTask(for: task.url, editing: task)
        try store(tasks.filter { $0.id != task.id })
        if checkingTaskID == task.id { checkTask?.cancel() }
        NotificationCenter.default.post(name: Self.tasksDidChange, object: self)
        armTimer()
    }

    private func store(_ updated: [NotifyMeTask]) throws {
        do {
            if let storageError { throw storageError }
            try FileManager.default.createDirectory(at: storageURL.deletingLastPathComponent(), withIntermediateDirectories: true)
            let saved = updated.flatMap { [$0] + (legacyDuplicates[$0.id] ?? []) }
            try JSONEncoder().encode(saved).write(to: storageURL, options: .atomic)
            tasks = updated
            if !legacyDuplicates.isEmpty {
                let kept = Set(updated.map(\.id))
                legacyDuplicates = legacyDuplicates.filter { kept.contains($0.key) }
            }
        } catch {
            NSLog("[Notify Me] Could not save notifications: %@", error.localizedDescription)
            throw DescribedExtensionError.message("Safari couldn’t save your notifications. Check that Safari can write to its profile and try again.")
        }
    }

    private func armTimer(retryDelay: TimeInterval = 0) {
        timer?.invalidate()
        timer = nil
        guard engine != nil, checkTask == nil, let next = tasks.map(\.nextCheck).min() else { return }
        let delay = max(0.1, retryDelay, min(60, next.timeIntervalSinceNow))
        let timed = Timer(timeInterval: delay, repeats: false) { [weak self] _ in
            Task { @MainActor in self?.runDueCheck() }
        }
        timed.tolerance = min(5, delay * 0.05)
        RunLoop.main.add(timed, forMode: .common)
        timer = timed
    }

    private func runDueCheck() {
        guard checkTask == nil, let engine else { return }
        guard let task = tasks.min(by: { $0.nextCheck < $1.nextCheck }), task.nextCheck <= .now else {
            armTimer()
            return
        }
        checkingTaskID = task.id
        checkTask = Task {
            var retryDelay: TimeInterval = 0
            defer {
                checkingTaskID = nil
                checkTask = nil
                armTimer(retryDelay: retryDelay)
            }
            if let notice = task.pendingNotice {
                let delivered = await deliver(task, body: notice)
                guard !Task.isCancelled, let index = tasks.firstIndex(of: task) else { return }
                var all = tasks
                if delivered || task.schedule.onceAt.map({ Date.now > $0.addingTimeInterval(6 * 3600) }) ?? true {
                    all.remove(at: index)
                } else {
                    all[index].nextCheck = Date.now.addingTimeInterval(60)
                }
                do {
                    try store(all)
                    NotificationCenter.default.post(name: Self.tasksDidChange, object: self)
                } catch {
                    tasks = all
                    retryDelay = 60
                }
                return
            }
            let result = await check(task, using: engine)
            Self.log("checked \(task.url.host ?? "") \(task.summary) [\(task.schedule.isOneOff ? "once" : "repeating")]: \(result.map { "notify=\($0.notify) matching=\($0.matching) read=\($0.detail.map { "\"\($0)\"" } ?? "ai")" } ?? "page unreadable")")
            guard !Task.isCancelled, tasks.contains(task) else { return }
            var updated = task
            var delivered = false
            if let result {
                // A one-off ("At") check always reports its outcome: a silent "not met" read as a lost alert.
                if let body = result.notify ? task.summary : task.schedule.isOneOff ? Self.notMetMessage(for: task) : nil {
                    delivered = await deliver(task, body: body)
                    if !delivered && task.schedule.isOneOff { updated.pendingNotice = body }
                } else {
                    delivered = true
                }
                if delivered {
                    updated.wasMatching = result.matching
                    if let digest = result.digest { updated.previousDigest = digest }
                    if let evidence = result.evidence { updated.priorEvidence = evidence }
                }
            }
            guard !Task.isCancelled, let index = tasks.firstIndex(of: task) else { return }
            var all = tasks
            if let onceAt = task.schedule.onceAt {
                // A one-off check is done once its outcome was delivered. A failed read retries every 5 minutes; a refused
                // delivery (notifications off) keeps its outcome in `pendingNotice` and resends it every minute, up to 6 hours.
                if (result != nil && delivered) || Date.now > onceAt.addingTimeInterval(6 * 3600) {
                    all.remove(at: index)
                } else {
                    updated.nextCheck = Date.now.addingTimeInterval(result == nil ? 300 : 60)
                    all[index] = updated
                }
            } else {
                updated.nextCheck = task.schedule.nextCheck(after: .now, startingAt: task.scheduleStart)
                all[index] = updated
            }
            let finishedOneOff = all.count != tasks.count
            do {
                try store(all)
                if finishedOneOff { NotificationCenter.default.post(name: Self.tasksDidChange, object: self) }
            } catch {
                // Keep the in-memory run state so a disk failure cannot repeat the same alert every retry.
                tasks = all
                retryDelay = 60
            }
        }
    }

    private struct CheckResult {
        let notify: Bool
        let matching: Bool
        var digest: String?
        var evidence: [String]?
        var detail: String?
    }

    private func check(_ task: NotifyMeTask, using engine: BrowserEngine) async -> CheckResult? {
        if let destination = task.aiDestination {
            guard destination == NotifyMeAIDestination.configured.destination, let previous = task.priorEvidence else { return nil }
            var pageWasReady = false
            let candidates: [NotifyMePage.Candidate]? = await pollPage(for: task, using: engine) { tab in
                let snapshot = try await NotifyMePage.snapshot(on: tab, url: task.url)
                guard !snapshot.isEmpty else { return nil }
                defer { pageWasReady = true }
                // Give dynamic pages one more cycle to fill in content after the document loads.
                return pageWasReady ? snapshot : nil
            }
            guard let candidates, !Task.isCancelled, tasks.contains(task) else { return nil }
            guard let matches = try? await NotifyMePage.verify(
                task.prompt, url: task.url, candidates: candidates, destination: destination, previousEvidence: previous
            ) else { return nil }
            return CheckResult(notify: matches && (task.schedule.isOneOff || !task.wasMatching), matching: matches,
                               evidence: candidates.map(\.digest))
        }

        guard let target = task.target else { return nil }
        var previous: String?
        let sample: NotifyMeSample? = await pollPage(for: task, using: engine) { tab in
            do {
                let sample = try await NotifyMePage.read(target, on: tab, url: task.url)
                defer { previous = sample?.digest }
                // Whole-page text can keep ticking (clocks, counters); take its second read instead of waiting to settle.
                let settled = target == NotifyMeLocalPlan.pageTarget ? previous != nil : sample?.digest == previous
                guard let sample, settled else { return nil }
                return sample
            } catch {
                previous = nil
                throw error
            }
        }
        guard let sample, let result = task.evaluation(of: sample) else { return nil }
        return CheckResult(notify: result.notify, matching: result.matching, digest: sample.digest,
                           detail: String(sample.text.prefix(80)))
    }

    private func pollPage<Value>(for task: NotifyMeTask, using engine: BrowserEngine,
                                 read: (BrowserTabEngine) async throws -> Value?) async -> Value? {
        guard NotifyMeTask.pageURL(task.url) != nil else { return nil }
        let tab = engine.createTab(initialURL: task.url, parentView: nil, isPrivate: false, active: false)
        tab.setAudioMuted(true)
        tab.setAutomaticTopEdgeSamplingEnabled(false)
        tab.setPreviewSnapshotPaused(true)
        checkingTab = tab
        defer {
            if checkingTab === tab {
                tab.closeTab()
                checkingTab = nil
            }
        }
        let deadline = ContinuousClock.now + .seconds(22)
        while ContinuousClock.now < deadline {
            do {
                try await Task.sleep(for: .seconds(1))
                if let value = try await read(tab) { return value }
            } catch is CancellationError {
                return nil
            } catch {
                // A new render frame or page load can make the snapshot temporarily unavailable.
            }
        }
        return nil
    }

    func refreshNotificationPermission(requestIfNeeded: Bool = false) {
        guard Bundle.main.bundleURL.pathExtension == "app", !tasks.isEmpty else { return }
        if requestIfNeeded { permissionTask?.cancel() }
        guard requestIfNeeded || permissionTask == nil else { return }
        permissionTask = Task {
            defer {
                if !Task.isCancelled { permissionTask = nil }
            }
            let center = UNUserNotificationCenter.current()
            let settings = await center.notificationSettings()
            guard !Task.isCancelled else { return }
            var message: String?
            switch settings.authorizationStatus {
            case .denied:
                message = Self.permissionDenied
            case .notDetermined where requestIfNeeded:
                do {
                    if try await !center.requestAuthorization(options: [.alert, .sound]) {
                        message = Self.permissionDenied
                    }
                } catch {
                    NSLog("[Notify Me] macOS refused the permission request: %@", error.localizedDescription)
                    message = "Safari couldn’t request macOS notification permission. Reopen Notify Me to try again."
                }
            default:
                break
            }
            guard !Task.isCancelled else { return }
            setPermissionError(message)
        }
    }

    private func setPermissionError(_ message: String?) {
        guard message != permissionError else { return }
        permissionError = message
        NotificationCenter.default.post(name: Self.tasksDidChange, object: self)
    }

    private static func notMetMessage(for task: NotifyMeTask, at date: Date = .now) -> String {
        let formatter = DateFormatter()
        formatter.locale = .current
        formatter.dateFormat = "HH:mm"
        return "Checked at \(formatter.string(from: date)) — not met: \(task.summary)"
    }

    private func deliver(_ task: NotifyMeTask, body: String) async -> Bool {
        guard Bundle.main.bundleURL.pathExtension == "app" else { return false }
        let center = UNUserNotificationCenter.current()
        let settings = await center.notificationSettings()
        Self.log("deliver: authorization=\(settings.authorizationStatus.rawValue) alertStyle=\(settings.alertStyle.rawValue)")
        guard !Task.isCancelled, tasks.contains(task) else { return false }
        switch settings.authorizationStatus {
        case .denied:
            Self.log("deliver: notifications are off for Safarium in System Settings")
            setPermissionError(Self.permissionDenied)
            return false
        case .notDetermined:
            // Never asked (or the request at setup was dismissed): ask now, and keep the outcome until it can be shown.
            refreshNotificationPermission(requestIfNeeded: true)
            return false
        default:
            setPermissionError(nil)
        }
        let content = UNMutableNotificationContent()
        content.title = task.url.host ?? "Notify Me"
        content.body = body
        content.sound = .default
        let request = UNNotificationRequest(identifier: UUID().uuidString, content: content, trigger: nil)
        do {
            try await center.add(request)
            Self.log("deliver: notification posted")
            guard !Task.isCancelled, tasks.contains(task) else {
                center.removePendingNotificationRequests(withIdentifiers: [request.identifier])
                center.removeDeliveredNotifications(withIdentifiers: [request.identifier])
                return false
            }
            return true
        } catch {
            Self.log("deliver failed: \(error.localizedDescription)")
            NSLog("[Notify Me] macOS could not deliver a notification: %@", error.localizedDescription)
            return false
        }
    }

    nonisolated func userNotificationCenter(
        _ center: UNUserNotificationCenter, willPresent notification: UNNotification
    ) async -> UNNotificationPresentationOptions {
        [.banner, .list, .sound]
    }
}
