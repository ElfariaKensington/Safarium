#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace safarium {

enum class NotifyOperation { changes, contains, doesNotContain, equals, above, atLeast, below, atMost, clockAtLeast, clockAtMost };
enum class NotifyFrequency { minutes, hours, days, weeks, months };

struct NotifyTarget {
    std::string selector, tag, context;
    bool operator==(const NotifyTarget&) const = default;
};
struct NotifySample {
    std::string text, language;
    std::string digest() const;
    static std::string digest(const std::string& text);
    std::optional<double> numericValue() const;
};
struct NotifyCondition {
    NotifyOperation operation = NotifyOperation::changes;
    std::optional<std::string> text;
    std::optional<double> number;
    bool isValid() const;
    bool isMinuteClock() const;
    bool isClockThreshold() const {
        return operation == NotifyOperation::clockAtLeast || operation == NotifyOperation::clockAtMost;
    }
    std::optional<bool> matches(const NotifySample& sample, const std::string& previousDigest) const;
    bool operator==(const NotifyCondition&) const = default;
};
struct NotifyCandidate {
    NotifyTarget target;
    std::string text, context;
};
struct NotifyPlan {
    std::string summary;
    NotifyCondition condition;
    std::optional<size_t> elementIndex;
    bool isExact = false;
    static const NotifyTarget pageTarget;
    static std::optional<NotifyPlan> make(const std::string& prompt, const std::vector<NotifyCandidate>& candidates);
    static std::optional<double> parseNumber(const std::string& raw);
};
struct NotifySchedule {
    int interval = 1;
    NotifyFrequency unit = NotifyFrequency::hours;
    int hour = 0, minute = 0;
    std::optional<double> onceAt;
    bool isOneOff() const { return onceAt.has_value(); }
    bool isValid() const;
    double nextCheck(double after, double anchor) const;
    std::string summary(double relativeTo = -1) const;
    bool operator==(const NotifySchedule&) const = default;
};
struct NotifyEvaluation { bool notify = false, matching = false; };
std::optional<NotifyEvaluation> evaluateNotify(const NotifyCondition& condition, const NotifySample& sample,
                                               const std::string& previousDigest, bool wasMatching, bool isOneOff);
std::string notifyNextCheckLabel(double nextCheck, double now);
bool isNotifyPageURL(const std::string& url);

} // namespace safarium
