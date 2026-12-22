#pragma once

#include "math_types.hpp"
#include <cstdint>

namespace safarium {

// CEF owns the native inspector. This stores the original window attributes
// while it is attached to the browser's content area.
struct DevToolsWindowState {
    uintptr_t window = 0;
    uintptr_t root = 0;
    uintptr_t owner = 0;
    uintptr_t originalStyle = 0;
    lg::Rect originalFrame{};
    uintptr_t separateHost = 0;
    bool darkMode = false;
    int hoveredLight = -1;
    int pressedLight = -1;
    int cornerRadius = -1;
    int cornerWidth = 0;
    int cornerHeight = 0;
    bool docked = false;
};

bool layoutNativeDevTools(DevToolsWindowState& state, uintptr_t handle,
                          uintptr_t owner, lg::Rect bounds, bool docked, bool visible);

#ifdef _WIN32
void releaseNativeDevToolsWindow(DevToolsWindowState& state);
void focusNativeDevToolsWindow(const DevToolsWindowState& state);
bool nativeDevToolsWindowFocused(const DevToolsWindowState& state);
void setNativeDevToolsDarkMode(DevToolsWindowState& state, bool dark);
#endif

#ifdef __APPLE__
bool nativeDevToolsWindowVisible(uintptr_t handle);
bool nativeDevToolsWindowFocused(uintptr_t handle);
void focusNativeDevToolsWindow(uintptr_t handle);
#endif

} // namespace safarium
