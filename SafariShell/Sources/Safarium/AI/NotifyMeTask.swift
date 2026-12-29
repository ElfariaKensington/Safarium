import CryptoKit
import Foundation

struct NotifyMeSchedule: Codable, Equatable {
    let interval: Int
    let unit: FrequencyUnit
    let hour: Int
    let minute: Int
    /// Set for a one-off check ("At"): the page is checked once at this moment and the alert is then removed.
    /// Missing in alerts saved before one-off checks existed, which decode as repeating.
    var onceAt: Date? = nil

    var isOneOff: Bool { onceAt != nil }

    var isValid: Bool {
        (1...999).contains(interval) && (0...23).contains(hour) && (0...59).contains(minute)
    }

    var time: Date {
        let calendar = Calendar.current
        let today = calendar.startOfDay(for: .now)
        return calendar.nextDate(after: today.addingTimeInterval(-1),
                                 matching: DateComponents(hour: hour, minute: minute),
                                 matchingPolicy: .strict) ?? .now
    }

    var summary: String { summary(relativeTo: .now) }

    func summary(relativeTo now: Date, calendar: Calendar = .autoupdatingCurrent) -> String {
        let formatter = DateFormatter()
        formatter.locale = .current
        formatter.timeZone = .current
        formatter.dateFormat = "HH:mm"
        if let onceAt {
            let timeLabel = formatter.string(from: onceAt)
            if calendar.isDate(onceAt, inSameDayAs: now) { return "Check once today at approximately \(timeLabel)" }
            if let tomorrow = calendar.date(byAdding: .day, value: 1, to: now), calendar.isDate(onceAt, inSameDayAs: tomorrow) {
                return "Check once tomorrow at approximately \(timeLabel)"
            }
            let day = DateFormatter()
            day.locale = .current
            day.timeZone = .current
            day.setLocalizedDateFormatFromTemplate(
                calendar.component(.year, from: onceAt) == calendar.component(.year, from: now) ? "EEEdMMM" : "EEEdMMMy")
            return "Check once on \(day.string(from: onceAt)) at approximately \(timeLabel)"
        }
        let timeLabel = formatter.string(from: time)
        if interval == 1 {
            switch unit {
            case .minutes: return "Check every minute"
            case .hours: return "Check every hour"
            case .days: return "Check daily at approximately \(timeLabel)"
            case .weeks: return "Check weekly at approximately \(timeLabel)"
            case .months: return "Check monthly at approximately \(timeLabel)"
            }
        }
        let cadence = "Check every \(interval) \(unit.rawValue.lowercased())"
        return unit.supportsSpecificTime ? "\(cadence) at approximately \(timeLabel)" : cadence
    }

    func nextCheck(after date: Date, startingAt anchor: Date, calendar: Calendar = .autoupdatingCurrent) -> Date {
        if let onceAt { return onceAt }
        if !unit.supportsSpecificTime {
            let duration = Double(interval) * (unit == .minutes ? 60 : 3600)
            let elapsed = max(0, date.timeIntervalSince(anchor))
            return anchor.addingTimeInterval((floor(elapsed / duration) + 1) * duration)
        }

        let component: Calendar.Component
        switch unit {
        case .months: component = .month
        default: component = .day
        }
        let step = interval * (unit == .weeks ? 7 : 1)
        let anchorDay = calendar.startOfDay(for: anchor)
        let dateDay = calendar.startOfDay(for: date)
        let reference = component == .month ? (calendar.dateInterval(of: .month, for: anchorDay)?.start ?? anchorDay) : anchorDay
        let referenceEnd = component == .month ? (calendar.dateInterval(of: .month, for: dateDay)?.start ?? dateDay) : dateDay
        let elapsed = calendar.dateComponents([component], from: reference, to: referenceEnd).value(for: component) ?? 0
        let firstIndex = unit == .days && interval == 1 ? 0 : 1
        let index = max(firstIndex, elapsed / step)

        func occurrence(at index: Int) -> Date? {
            guard let day = calendar.date(byAdding: component, value: index * step, to: anchorDay) else { return nil }
            return calendar.date(bySettingHour: hour, minute: minute, second: 0, of: day)
        }

        if let candidate = occurrence(at: index), candidate > date { return candidate }
        return occurrence(at: index + 1) ?? date.addingTimeInterval(86400)
    }
}

struct NotifyMeCondition: Codable, Equatable {
    enum Operation: String, Codable {
        case changes, contains, doesNotContain, equals, above, atLeast, below, atMost
    }

    let operation: Operation
    let text: String?
    let number: Double?

    var isValid: Bool {
        switch operation {
        case .changes: return true
        case .contains, .doesNotContain, .equals:
            return text.map { !$0.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty && $0.utf8.count <= 600 } ?? false
        case .above, .atLeast, .below, .atMost: return number?.isFinite == true
        }
    }

    func matches(_ sample: NotifyMeSample, previousDigest: String) -> Bool? {
        let value = sample.text
        switch operation {
        case .changes: return sample.digest != previousDigest
        case .contains:
            return text.map { value.localizedCaseInsensitiveContains($0) }
        case .doesNotContain:
            return text.map { !value.localizedCaseInsensitiveContains($0) }
        case .equals:
            return text.map { value.caseInsensitiveCompare($0) == .orderedSame }
        case .above, .atLeast, .below, .atMost:
            guard let number, let actual = sample.numericValue else { return nil }
            return switch operation {
            case .above: actual > number
            case .atLeast: actual >= number
            case .below: actual < number
            case .atMost: actual <= number
            default: nil
            }
        }
    }
}

struct NotifyMeTarget: Codable, Equatable {
    let selector: String
    let tag: String
    let context: String
}

struct NotifyMeSample: Decodable {
    let text: String
    let language: String

    var digest: String { Self.digest(text) }

    static func digest(_ text: String) -> String {
        SHA256.hash(data: Data(text.utf8)).description
    }

    var numericValue: Double? {
        let locale = language.isEmpty ? Locale.current : Locale(identifier: language)
        let decimal = locale.decimalSeparator ?? "."
        let grouping = locale.groupingSeparator ?? ","
        let clean = text.replacingOccurrences(of: "\u{2212}", with: "-")
        let groupPattern = grouping.allSatisfy(\.isWhitespace) ? "[\\p{Zs}]" : NSRegularExpression.escapedPattern(for: grouping)
        let decimalPattern = NSRegularExpression.escapedPattern(for: decimal)
        let pattern = "[+-]?(?:[0-9]{1,3}(?:\(groupPattern)[0-9]{3})+|[0-9]+)(?:\(decimalPattern)[0-9]+)?"
        guard let regex = try? NSRegularExpression(pattern: pattern) else { return nil }
        let matches = regex.matches(in: clean, range: NSRange(clean.startIndex..., in: clean))
        guard matches.count == 1, let range = Range(matches[0].range, in: clean) else { return nil }
        var value = String(clean[range])
        if grouping.allSatisfy(\.isWhitespace) {
            value.removeAll(where: \.isWhitespace)
        } else {
            value = value.replacingOccurrences(of: grouping, with: "")
        }
        return Double(value.replacingOccurrences(of: decimal, with: "."))
    }
}

struct NotifyMeAIDestination: Codable, Equatable {
    let provider: DescribedExtensionProvider
    let endpoint: String

    static var configured: (feature: AIProviderFeature, destination: Self) {
        let feature: AIProviderFeature = DescribedExtensionProvider.selection(for: .notifyMe) == nil
            ? .describedExtension : .notifyMe
        let provider = DescribedExtensionProvider.selected(for: feature)
        return (feature, Self(provider: provider, endpoint: provider.endpoint(for: feature)))
    }

    /// Whether the configured provider can run now, so setup never routes a request to an AI that isn't there.
    static var isReady: Bool {
        let (feature, destination) = configured
        let provider = destination.provider
        if provider.isCLI { return provider.isCLIInstalled }
        if provider.editableEndpoint { return URL(string: destination.endpoint)?.host?.isEmpty == false }
        return (try? provider.apiKey(for: feature))?.isEmpty == false
    }

    var displayName: String {
        guard provider.editableEndpoint, let url = URL(string: endpoint), let host = url.host else { return provider.title }
        let authority = url.port.map { "\(host):\($0)" } ?? host
        return "\(provider.title) (\(authority))"
    }
}

struct NotifyMeTask: Codable, Equatable, Identifiable {
    let id: UUID
    let url: URL
    let prompt: String
    let summary: String
    let target: NotifyMeTarget?
    let condition: NotifyMeCondition?
    let schedule: NotifyMeSchedule
    let scheduleStart: Date
    var nextCheck: Date
    var previousDigest: String
    var wasMatching: Bool
    // A stored destination records explicit permission for recurring checks.
    var aiDestination: NotifyMeAIDestination?
    var priorEvidence: [String]?
    /// A one-off check's outcome that macOS refused to show (notifications off); resent instead of checking again.
    var pendingNotice: String?

    var isValid: Bool {
        guard schedule.isValid, Self.pageURL(url) != nil else { return false }
        if aiDestination != nil { return target == nil && condition == nil && priorEvidence != nil }
        return target != nil && condition?.isValid == true
    }

    static func pageURL(_ url: URL?) -> URL? {
        guard let url, let scheme = url.scheme?.lowercased(), ["https", "http"].contains(scheme),
              url.host?.isEmpty == false, url.user == nil, url.password == nil else { return nil }
        return url
    }

    /// Match the desktop store's sameNotifyPage. Keep the actual URL for
    /// navigation and analysis, including every parameter and the fragment.
    struct PageKey: Hashable {
        private let page: String
        private let query: [String]
        private static let searchMetadata: Set<String> = [
            "client", "channel", "sca_esv", "sxsrf", "source", "sourceid", "ei", "sei", "iflsig",
            "uact", "oq", "gs_lp", "gs_lcp", "gs_lcrp", "sclient", "fbs", "ved", "ictx", "biw", "bih", "dpr"
        ]

        init(_ url: URL) {
            guard var parts = URLComponents(url: url, resolvingAgainstBaseURL: true) else {
                page = url.absoluteString
                query = []
                return
            }
            let raw = parts.percentEncodedQuery ?? ""
            parts.percentEncodedQuery = nil
            if parts.percentEncodedPath.hasSuffix("/") { parts.percentEncodedPath.removeLast() }
            page = parts.string ?? url.absoluteString
            let search = BrowserSettings.normalizedHost(from: url) == "google.com" &&
                         parts.percentEncodedPath.hasSuffix("/search")
            func decoded(_ value: Substring) -> String {
                let text = value.replacingOccurrences(of: "+", with: " ")
                return text.removingPercentEncoding ?? text
            }
            // Sort by name only so repeated values keep their original order.
            var parameters: [(name: Substring, raw: String)] = []
            // Like the desktop parser, preserve unnamed fields between
            // separators and ignore the final separator alone.
            var pairs = raw.split(separator: "&", omittingEmptySubsequences: false)
            if pairs.last?.isEmpty == true { pairs.removeLast() }
            for pair in pairs {
                let name = pair.prefix { $0 != "=" }
                let key = decoded(name)
                if key.hasPrefix("utm_") || ["gclid", "fbclid", "msclkid"].contains(key) ||
                   (search && Self.searchMetadata.contains(key)) { continue }
                let value = search && pair.hasPrefix("q=") ? "q=" + decoded(pair.dropFirst(2)) : String(pair)
                parameters.append((name, value))
            }
            query = parameters.sorted { $0.name < $1.name }.map(\.raw)
        }
    }

    func evaluation(of sample: NotifyMeSample) -> (notify: Bool, matching: Bool)? {
        guard let condition, let matches = condition.matches(sample, previousDigest: previousDigest) else { return nil }
        // A one-off check reports what holds at its moment; a repeating one alerts when the condition starts holding.
        let fresh = schedule.isOneOff || condition.operation == .changes || !wasMatching
        return (matches && fresh, matches)
    }
}
