#include "trackpad_replay.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string_view>

namespace safarium {
using namespace lg;
namespace {
constexpr double kFrequency = 120.0;
// Debug specifications are bounded to prevent a malformed decay or duration
// from allocating an unbounded sequence or stalling the event loop.
constexpr size_t kMaxEvents = 65536;

std::string_view trim(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
    return text;
}

// Swift uses compactMap(Double.init): invalid tokens are skipped, subsequent
// numeric values are still available, and omitted positions use defaults.
std::optional<std::vector<double>> values(std::string_view text) {
    std::vector<double> result;
    while (!text.empty()) {
        const auto separator = text.find(' ');
        auto token = text.substr(0, separator);
        text.remove_prefix(separator == std::string_view::npos ? text.size() : separator + 1);
        if (token.empty()) continue;
        std::string number(token);
        char* end = nullptr;
        const double value = std::strtod(number.c_str(), &end);
        if (end == number.c_str() || end != number.c_str() + number.size()) continue;
        if (!std::isfinite(value)) return {};
        result.push_back(value);
    }
    return result;
}

double valueAt(const std::vector<double>& entries, size_t index, double defaultValue) {
    return index < entries.size() ? entries[index] : defaultValue;
}

std::optional<Vec2> localPoint(Rect target, double xf, double yf) {
    if (target.w <= 0 || target.h <= 0) return {};
    const double x = target.x + target.w * xf, y = target.y + target.h * yf;
    if (!std::isfinite(x) || !std::isfinite(y) || std::abs(x) > std::numeric_limits<float>::max() ||
        std::abs(y) > std::numeric_limits<float>::max()) return {};
    return Vec2{float(x), float(y)};
}

InputEvent wheel(Vec2 point, bool horizontal, double delta, ScrollPhase phase) {
    auto event = InputEvent::signal(InputEvent::Scroll);
    event.x = point.x;
    event.y = point.y;
    // Swift posts the precise point-delta CGEvent field rounded to pixels.
    if (horizontal) event.dx = float(std::round(delta));
    else event.dy = float(std::round(delta));
    event.precise = true;
    event.phase = phase;
    return event;
}

InputEvent magnify(Vec2 point, double mag, ScrollPhase phase) {
    auto event = InputEvent::signal(InputEvent::Magnify);
    event.x = point.x;
    event.y = point.y;
    event.magnification = float(mag);
    event.phase = phase;
    return event;
}
}

std::optional<TrackpadReplaySequence> trackpadScrollEvents(const std::string& spec, Rect target) {
    auto text = trim(spec);
    const bool horizontal = text.starts_with("swipe ");
    if (horizontal) text.remove_prefix(6);
    auto parsed = values(text);
    if (!parsed) return {};
    const auto& p = *parsed;
    const double finger = valueAt(p, 0, 40);
    const double frameValue = valueAt(p, 1, 8);
    const double momentum = valueAt(p, 2, 60);
    const double decay = valueAt(p, 3, .955);
    const double xf = valueAt(p, 4, .5);
    const double yf = valueAt(p, 5, .5);
    const auto point = localPoint(target, xf, yf);
    if (!point || std::abs(finger) >= std::numeric_limits<int32_t>::max() ||
        std::abs(momentum) >= std::numeric_limits<int32_t>::max() || frameValue > double(kMaxEvents - 4) ||
        (std::abs(momentum) >= .5 && std::abs(decay) >= 1)) return {};
    const size_t frames = frameValue > 1 ? size_t(frameValue) : 1;
    TrackpadReplaySequence sequence;
    if (p.size() > 6) sequence.interval = std::max(1.0, p[6]) / 1000.0;
    sequence.events.reserve(frames + 4);
    sequence.events.push_back(wheel(*point, horizontal, 0, ScrollPhase::MayBegin));
    sequence.events.push_back(wheel(*point, horizontal, finger, ScrollPhase::Began));
    for (size_t i = 1; i < frames; ++i) sequence.events.push_back(wheel(*point, horizontal, finger, ScrollPhase::Changed));
    sequence.events.push_back(wheel(*point, horizontal, 0, ScrollPhase::Ended));
    if (momentum != 0) {
        double delta = momentum;
        sequence.events.push_back(wheel(*point, horizontal, delta, ScrollPhase::MomentumBegan));
        while (std::abs(delta) >= .5) {
            if (sequence.events.size() >= kMaxEvents - 1) return {};
            delta *= decay;
            sequence.events.push_back(wheel(*point, horizontal, delta, ScrollPhase::MomentumChanged));
        }
        sequence.events.push_back(wheel(*point, horizontal, 0, ScrollPhase::MomentumEnded));
    }
    return sequence;
}

std::optional<TrackpadReplaySequence> trackpadPinchEvents(const std::string& spec, Rect target) {
    auto parsed = values(spec);
    if (!parsed) return {};
    const auto& p = *parsed;
    const double total = valueAt(p, 0, -1.2);
    const double duration = valueAt(p, 1, .45);
    const double hold = valueAt(p, 2, 0);
    const auto point = localPoint(target, valueAt(p, 3, .5), valueAt(p, 4, .5));
    const double durationFrames = duration * kFrequency, holdFrames = hold * kFrequency;
    if (!point || !std::isfinite(durationFrames) || !std::isfinite(holdFrames) ||
        std::abs(total) >= std::numeric_limits<float>::max() || holdFrames < 0 ||
        std::max(2.0, durationFrames) + holdFrames >= double(kMaxEvents - 2)) return {};
    const size_t n = size_t(std::max(2.0, durationFrames));
    const size_t held = size_t(holdFrames);
    TrackpadReplaySequence sequence;
    sequence.events.reserve(n + held + 2);
    sequence.events.push_back(magnify(*point, 0, ScrollPhase::Began));
    for (size_t i = 0; i < n; ++i) {
        const double t = (double(i) + .5) / double(n);
        const double centered = 2 * t - 1;
        sequence.events.push_back(magnify(*point, total / double(n) * 1.5 * (1 - centered * centered), ScrollPhase::Changed));
    }
    for (size_t i = 0; i < held; ++i) sequence.events.push_back(magnify(*point, 0, ScrollPhase::Changed));
    sequence.events.push_back(magnify(*point, 0, ScrollPhase::Ended));
    return sequence;
}

bool TrackpadReplay::start(std::optional<TrackpadReplaySequence> sequence) {
    cancel();
    if (!sequence) return false;
    sequence_ = std::move(*sequence);
    return active();
}
bool TrackpadReplay::startScroll(const std::string& spec, Rect target) { return start(trackpadScrollEvents(spec, target)); }
bool TrackpadReplay::startPinch(const std::string& spec, Rect target) { return start(trackpadPinchEvents(spec, target)); }
void TrackpadReplay::cancel() {
    ++generation_;
    sequence_ = {};
    next_ = 0;
    elapsed_ = 0;
}
void TrackpadReplay::tick(double dt) {
    if (!active() || !std::isfinite(dt) || dt < 0) return;
    elapsed_ += dt;
    const auto generation = generation_;
    while (active() && elapsed_ + 1e-9 >= sequence_.interval) {
        elapsed_ = std::max(0., elapsed_ - sequence_.interval);
        const auto event = sequence_.events[next_++];
        // Dispatch a value rather than a reference to sequence storage so a
        // callback can safely cancel this replay or replace it with another.
        if (auto callback = onEvent) callback(event);
        if (generation != generation_) return;
    }
    if (!active()) cancel();
}

} // namespace safarium
