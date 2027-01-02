#pragma once

#include "math_types.hpp"
#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace safarium {

// Coordinates use the desktop's top-left orientation and the same units as margin.
inline lg::Rect tabDropWindowFrame(lg::Vec2 pointer, lg::Vec2 size, lg::Rect workArea,
                                   float margin, float titlebarOffset) {
    const auto limits = workArea.inset(margin);
    const float width = std::min(size.x, limits.w);
    const float height = std::min(size.y, limits.h);
    return {
        std::clamp(pointer.x - width / 2, limits.x, limits.right() - width),
        std::clamp(pointer.y - titlebarOffset, limits.y, limits.bottom() - height),
        width,
        height
    };
}

using TabWindowHandle = uintptr_t;
#ifdef __APPLE__
struct MacWindowPlacement;
std::shared_ptr<MacWindowPlacement> trackMacWindowPlacement(TabWindowHandle window,
    const std::string& frame, std::function<void(std::string)> changed);
struct MacWindowOcclusion;
std::shared_ptr<MacWindowOcclusion> trackMacWindowOcclusion(TabWindowHandle window,
    std::function<void(bool occluded)> changed);
#endif
#if defined(_WIN32) || defined(__linux__)
std::optional<bool> desktopAltHeld();
#endif
TabWindowHandle focusedTabWindow();
TabWindowHandle findTabWindowByTitle(const std::string& title);
// Return zero if the display is temporarily unavailable during a mode switch.
int tabWindowRefreshRate(TabWindowHandle window);
std::vector<TabWindowHandle> orderedTabWindows();
std::optional<lg::Vec2> tabDropPointInWindow(TabWindowHandle window);
void moveWindowToTabDrop(TabWindowHandle window);
bool setTabWindowOpacity(TabWindowHandle window, float alpha);

} // namespace safarium
