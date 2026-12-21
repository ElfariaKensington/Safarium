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
    bool docked = false;
};

bool layoutNativeDevTools(DevToolsWindowState& state, uintptr_t handle,
                          uintptr_t owner, lg::Rect bounds, bool docked, bool visible);

#ifdef __APPLE__
bool nativeDevToolsWindowVisible(uintptr_t handle);
bool nativeDevToolsWindowFocused(uintptr_t handle);
void focusNativeDevToolsWindow(uintptr_t handle);
#endif

} // namespace safarium
