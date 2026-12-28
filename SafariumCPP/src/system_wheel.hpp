#pragma once

#include "platform.hpp"
#include <algorithm>
#include <cmath>
#ifdef __APPLE__
#include "web_scroller_mac.hpp"
#elif defined(_WIN32)
#include <windows.h>
#ifdef near
#undef near
#endif
#ifdef far
#undef far
#endif
#elif defined(__linux__)
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string_view>
#endif

namespace safarium {

// Keep the physical step count separate from page travel. System settings
// can make one tick move a whole page without arming refresh any sooner.
inline float wheelDetents(float hostDelta) {
#ifdef __APPLE__
    return hostDelta / 12.f;
#elif defined(__linux__)
    return hostDelta / 42.f;
#else
    return hostDelta;
#endif
}

inline float wheelLineDistance(unsigned lines, float lineHeight, float viewport) {
    return std::min(lines * lineHeight, viewport);
}

#ifdef __linux__
inline float desktopWheelFactor() {
    // X11 supplies discrete button events. Keep the server's event count
    // and apply Plasma's additional line setting only on KDE desktops.
    static const auto config = []() -> std::filesystem::path {
        const char* desktop = std::getenv("XDG_CURRENT_DESKTOP");
        if (!desktop || std::string_view(desktop).find("KDE") == std::string_view::npos) return {};
        if (const char* dir = std::getenv("XDG_CONFIG_HOME"); dir && *dir)
            return std::filesystem::path(dir) / "kdeglobals";
        if (const char* home = std::getenv("HOME")) return std::filesystem::path(home) / ".config/kdeglobals";
        return {};
    }();
    if (config.empty()) return 1;
    using Clock = std::chrono::steady_clock;
    static Clock::time_point nextCheck{};
    static float factor = 1;
    if (Clock::now() < nextCheck) return factor;
    nextCheck = Clock::now() + std::chrono::seconds(1);
    factor = 1;
    std::ifstream file(config);
    bool kde = false;
    for (std::string line; std::getline(file, line);) {
        if (line.starts_with('[')) kde = line == "[KDE]";
        if (kde && line.starts_with("WheelScrollLines=")) {
            const char* start = line.c_str() + sizeof("WheelScrollLines=") - 1;
            char* end = nullptr;
            const long count = std::strtol(start, &end, 10);
            if (end != start && !*end && count >= 0 && count <= 100) factor = float(count) / 3.f;
            break;
        }
    }
    return factor;
}
#endif

inline lg::Vec2 systemWheelPoints(float x, float y, float viewportHeight) {
#ifdef __APPLE__
    // AppKit reports non-precise scrolling deltas in lines. Undo the host
    // conversion and use the same logical line as the keyboard.
    x = wheelDetents(x) * 40.f;
    y = wheelDetents(y) * 40.f;
    SafariumWheelPoints(&x, &y);
#elif defined(_WIN32)
    UINT count = 3;
    if (y && SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &count, 0)) {
        // The page's keyboard line is 40 logical pixels. A page setting
        // uses the visible viewport, including when it changes size.
        y *= count == WHEEL_PAGESCROLL ? viewportHeight : wheelLineDistance(count, 40, viewportHeight);
    } else y *= 40;
    if (x) {
        if (!SystemParametersInfoW(SPI_GETWHEELSCROLLCHARS, 0, &count, 0)) count = 3;
        x *= count * 8.f;
    }
#elif defined(__linux__)
    const float factor = desktopWheelFactor();
    x *= factor;
    y *= factor;
#endif
    return {x, y};
}
} // namespace safarium
