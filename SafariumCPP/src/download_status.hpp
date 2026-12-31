#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace safarium {

// Match the decimal file sizes used by Finder.
inline std::string downloadSize(int64_t bytes) {
    constexpr const char* units[] = {"B", "KB", "MB", "GB", "TB", "PB", "EB"};
    double value = double(std::max<int64_t>(0, bytes));
    int unit = 0;
    while (value >= 999.95) {
        value /= 1000;
        ++unit;
    }
    char number[32];
    std::snprintf(number, sizeof(number), "%.1f", value);
    std::string result(number);
    if (result.ends_with(".0")) result.resize(result.size() - 2);
    return result + " " + units[unit];
}

inline std::string downloadETA(double seconds, bool compact) {
    const auto count = [compact](double n, const char* unit, const char* shortUnit) {
        auto value = std::max<int64_t>(1, std::llround(n));
        if (compact) return std::to_string(value) + " " + shortUnit;
        return std::to_string(value) + " " + unit + (value == 1 ? "" : "s");
    };
    if (std::round(seconds) < 60) return count(seconds, "second", "sec");
    const auto minutes = std::llround(seconds / 60);
    if (minutes < 60) return count(minutes, "minute", "min");
    auto eta = count(minutes / 60, "hour", "hr");
    if (minutes % 60) eta += " " + count(minutes % 60, "minute", "min");
    return eta;
}

inline std::string downloadProgress(int64_t received, int64_t total, double speed, bool compact = false) {
    std::string text = downloadSize(received);
    if (total > 0) text += " of " + downloadSize(total);
    if (speed >= 1) {
        text += " (" + downloadSize(int64_t(speed)) + (compact ? "/s)" : "/sec)");
        if (total > received)
            text += " — " + downloadETA((total - received) / speed, compact) + (compact ? " left" : " remaining");
    }
    return text;
}

// Keep the estimate visible even when the viewport constrains the panel.
template <class Fits>
std::string compactDownloadProgress(int64_t received, int64_t total, double speed, Fits fits) {
    auto text = downloadProgress(received, total, speed, true);
    if (fits(text) || speed < 1) return text;
    if (total <= received) return downloadSize(received);
    const auto eta = downloadETA((total - received) / speed, true) + " left";
    text = downloadProgress(received, total, 0) + " — " + eta;
    return fits(text) ? text : eta;
}

} // namespace safarium
