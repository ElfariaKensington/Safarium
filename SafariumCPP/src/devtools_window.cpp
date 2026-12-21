#include "devtools_window.hpp"
#include <algorithm>

#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include <X11/Xlib.h>
#endif

namespace safarium {

bool layoutNativeDevTools(DevToolsWindowState& state, uintptr_t handle,
                          uintptr_t owner, lg::Rect bounds, bool docked, bool visible) {
#ifdef _WIN32
    auto window = reinterpret_cast<HWND>(handle);
    auto parent = reinterpret_cast<HWND>(owner);
    if (!IsWindow(window)) return false;
    if (state.window != handle) {
        state = {};
        window = GetAncestor(window, GA_ROOT);
        state.window = handle;
        state.root = reinterpret_cast<uintptr_t>(window);
        state.originalStyle = GetWindowLongPtrW(window, GWL_STYLE);
        RECT frame{};
        GetWindowRect(window, &frame);
        state.originalFrame = {float(frame.left), float(frame.top), float(frame.right-frame.left),
                               float(frame.bottom-frame.top)};
    } else {
        window = reinterpret_cast<HWND>(state.root);
    }
    if (!docked || !IsWindow(parent)) {
        if (state.docked) {
            SetParent(window, nullptr);
            SetWindowLongPtrW(window, GWL_STYLE, state.originalStyle);
            const auto frame = state.originalFrame;
            SetWindowPos(window, nullptr, int(frame.x), int(frame.y), int(frame.w), int(frame.h),
                SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
            state.docked = false;
            state.owner = 0;
        }
        if (visible != bool(IsWindowVisible(window))) ShowWindow(window, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
        return true;
    }
    if (!state.docked || state.owner != owner) {
        SetWindowLongPtrW(window, GWL_STYLE, (state.originalStyle & ~(WS_POPUP | WS_CAPTION |
            WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) | WS_CHILD);
        SetParent(window, parent);
        state.docked = true;
        state.owner = owner;
    }
    if (!visible) {
        if (IsWindowVisible(window)) ShowWindow(window, SW_HIDE);
        return true;
    }
    const float scale = std::max(1.f, GetDpiForWindow(parent) / 96.f);
    SetWindowPos(window, nullptr, int(bounds.x * scale), int(bounds.y * scale),
        int(bounds.w * scale), int(bounds.h * scale), SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    if (visible != bool(IsWindowVisible(window))) ShowWindow(window, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
    return true;
#elif defined(__linux__)
    if (!handle) return false;
    Display* display = XOpenDisplay(nullptr);
    if (!display) return false;
    const Window window = handle;
    if (state.window != handle) {
        state = {};
        state.window = handle;
    }
    if (!docked || !owner) {
        if (state.docked) {
            XReparentWindow(display, window, DefaultRootWindow(display), 80, 80);
            XResizeWindow(display, window, 900, 650);
            state.docked = false;
            state.owner = 0;
        }
        if (visible) XMapWindow(display, window); else XUnmapWindow(display, window);
    } else {
        if (!state.docked || state.owner != owner) {
            XReparentWindow(display, window, owner, int(bounds.x), int(bounds.y));
            state.docked = true;
            state.owner = owner;
        }
        XMoveResizeWindow(display, window, int(bounds.x), int(bounds.y),
            unsigned(std::max(1.f, bounds.w)), unsigned(std::max(1.f, bounds.h)));
        if (visible) XMapWindow(display, window); else XUnmapWindow(display, window);
    }
    XFlush(display);
    XCloseDisplay(display);
    return true;
#else
    return false;
#endif
}

} // namespace safarium
