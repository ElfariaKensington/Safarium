#include "tab_drop_window.hpp"

#ifdef _WIN32
#include <windows.h>
#include "window_shadow_win.hpp"
#elif defined(__linux__)
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#ifdef SAFARIUM_XRANDR
#include <X11/extensions/Xrandr.h>
#include <cmath>
#endif
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>
#endif

namespace safarium {

#ifdef _WIN32
int tabWindowRefreshRate(TabWindowHandle handle) {
    auto window = reinterpret_cast<HWND>(handle);
    if (!window) window = GetActiveWindow();
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    const auto monitor = MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY);
    if (!GetMonitorInfoW(monitor, &info)) return 0;
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode)) return 0;
    return mode.dmDisplayFrequency > 1 ? int(mode.dmDisplayFrequency) : 0;
}
#elif defined(SAFARIUM_XRANDR)
int tabWindowRefreshRate(TabWindowHandle handle) {
    Display* display = XOpenDisplay(nullptr);
    if (!display) return 0;
    const auto root = DefaultRootWindow(display);
    int x = 0, y = 0;
    Window child{};
    XWindowAttributes attrs{};
    if (handle && XGetWindowAttributes(display, handle, &attrs))
        XTranslateCoordinates(display, handle, root, attrs.width / 2, attrs.height / 2, &x, &y, &child);
    int hz = 0;
    if (auto* resources = XRRGetScreenResourcesCurrent(display, root)) {
        for (int i = 0; i < resources->ncrtc; ++i) {
            auto* crtc = XRRGetCrtcInfo(display, resources, resources->crtcs[i]);
            if (!crtc) continue;
            const bool contains = x >= crtc->x && y >= crtc->y &&
                x < crtc->x + int(crtc->width) && y < crtc->y + int(crtc->height);
            for (int j = 0; j < resources->nmode; ++j) {
                const auto& mode = resources->modes[j];
                if (mode.id != crtc->mode || !mode.hTotal || !mode.vTotal) continue;
                const double rate = double(mode.dotClock) / mode.hTotal / mode.vTotal;
                if (contains || !hz) hz = int(std::round(rate));
                break;
            }
            XRRFreeCrtcInfo(crtc);
            if (contains && hz) break;
        }
        XRRFreeScreenResources(resources);
    }
    XCloseDisplay(display);
    return hz;
}
#else
int tabWindowRefreshRate(TabWindowHandle) { return 0; }
#endif

TabWindowHandle focusedTabWindow() {
#ifdef _WIN32
    return reinterpret_cast<TabWindowHandle>(GetActiveWindow());
#elif defined(__linux__)
    Display* display = XOpenDisplay(nullptr);
    if (!display) return 0;
    Window window = None;
    int revert = 0;
    XGetInputFocus(display, &window, &revert);
    XCloseDisplay(display);
    return window != PointerRoot ? window : 0;
#else
    return 0;
#endif
}

std::vector<TabWindowHandle> orderedTabWindows() {
    std::vector<TabWindowHandle> result;
#ifdef _WIN32
    EnumWindows([](HWND hwnd, LPARAM lparam) -> BOOL {
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
        auto* list = reinterpret_cast<std::vector<TabWindowHandle>*>(lparam);
        list->push_back(reinterpret_cast<TabWindowHandle>(hwnd));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&result));
#endif
    return result;
}

#ifdef __linux__
namespace {
struct GtkFrameExtents { int left = 0, right = 0, top = 0, bottom = 0; };
GtkFrameExtents readGtkFrameExtents(Display* display, Window window) {
    GtkFrameExtents ext{};
    if (!display || !window) return ext;
    Atom propAtom = XInternAtom(display, "_GTK_FRAME_EXTENTS", True);
    if (propAtom == None) return ext;
    Atom actualType = None;
    int actualFormat = 0;
    unsigned long nitems = 0, bytesAfter = 0;
    unsigned char* prop = nullptr;
    if (XGetWindowProperty(display, window, propAtom, 0, 4, False, XA_CARDINAL,
                           &actualType, &actualFormat, &nitems, &bytesAfter, &prop) == Success && prop) {
        if (nitems >= 4 && actualFormat == 32) {
            const auto* vals = reinterpret_cast<const unsigned long*>(prop);
            ext.left = int(vals[0]);
            ext.right = int(vals[1]);
            ext.top = int(vals[2]);
            ext.bottom = int(vals[3]);
        }
        XFree(prop);
    }
    return ext;
}
float readLinuxDisplayScale(Display* display) {
    if (const char* gdk = std::getenv("GDK_SCALE")) {
        float v = std::strtof(gdk, nullptr);
        if (v >= 1.f && v <= 4.f) return v;
    }
    if (const char* qt = std::getenv("QT_SCALE_FACTOR")) {
        float v = std::strtof(qt, nullptr);
        if (v >= 1.f && v <= 4.f) return v;
    }
    if (display) {
        if (const char* rms = XResourceManagerString(display)) {
            const char* p = rms;
            while (*p) {
                const char* s = p;
                while (*p && *p != '\n') ++p;
                const char* e = p;
                if (*p == '\n') ++p;
                while (s < e && std::isspace(static_cast<unsigned char>(*s))) ++s;
                if (size_t(e - s) > 8 && std::strncmp(s, "Xft.dpi:", 8) == 0) {
                    float dpi = std::strtof(s + 8, nullptr);
                    if (dpi >= 48.f && dpi <= 768.f) return std::clamp(dpi / 96.f, 1.f, 4.f);
                }
            }
        }
    }
    return 1.f;
}
} // namespace
#endif

std::optional<lg::Vec2> tabDropPointInWindow(TabWindowHandle handle) {
    if (!handle) return {};
    std::optional<lg::Vec2> point;
#ifdef _WIN32
    const HWND window = reinterpret_cast<HWND>(handle);
    POINT cursor{};
    RECT client{};
    if (IsWindowVisible(window) && !IsIconic(window) && GetCursorPos(&cursor) &&
        ScreenToClient(window, &cursor) && GetClientRect(window, &client) && PtInRect(&client, cursor)) {
        const float scale = GetDpiForWindow(window) / 96.f;
        point = lg::Vec2{cursor.x / scale, cursor.y / scale};
    }
#elif defined(__linux__)
    Display* display = XOpenDisplay(nullptr);
    if (!display) return {};
    XWindowAttributes frame{};
    Window root{}, child{};
    int x{}, y{}, localX{}, localY{};
    unsigned int mask{};
    if (XGetWindowAttributes(display, handle, &frame) && frame.map_state == IsViewable &&
        XQueryPointer(display, handle, &root, &child, &x, &y, &localX, &localY, &mask)) {
        const auto ext = readGtkFrameExtents(display, handle);
        const int contentW = std::max(0, frame.width - ext.left - ext.right);
        const int contentH = std::max(0, frame.height - ext.top - ext.bottom);
        const int cx = localX - ext.left;
        const int cy = localY - ext.top;
        if (cx >= 0 && cy >= 0 && cx < contentW && cy < contentH) {
            const float scale = readLinuxDisplayScale(display);
            point = lg::Vec2{float(cx) / scale, float(cy) / scale};
        }
    }
    XCloseDisplay(display);
#endif
    return point;
}

bool setTabWindowOpacity(TabWindowHandle handle, float alpha) {
    if (!handle) return false;
    const bool ghosted = alpha < 1.f;
#ifdef _WIN32
    const HWND window = reinterpret_cast<HWND>(handle);
    if (!IsWindow(window)) return false;
    const auto style = GetWindowLongPtrW(window, GWL_EXSTYLE);
    if (ghosted) {
        if (!(style & WS_EX_LAYERED)) {
            SetLastError(0);
            if (!SetWindowLongPtrW(window, GWL_EXSTYLE, style | WS_EX_LAYERED) && GetLastError()) return false;
            SetPropW(window, L"SafariumTabDragAddedLayered", reinterpret_cast<HANDLE>(1));
        }
        if (SetLayeredWindowAttributes(window, 0, BYTE(alpha * 255 + .5f), LWA_ALPHA)) {
            window_shadow::refresh(window);
            return true;
        }
        setTabWindowOpacity(handle, 1.f);
        return false;
    }
    SetLayeredWindowAttributes(window, 0, 255, LWA_ALPHA);
    if (RemovePropW(window, L"SafariumTabDragAddedLayered"))
        SetWindowLongPtrW(window, GWL_EXSTYLE, style & ~WS_EX_LAYERED);
    window_shadow::refresh(window);
    return true;
#elif defined(__linux__)
    Display* display = XOpenDisplay(nullptr);
    if (!display) return false;
    XWindowAttributes attributes{};
    if (!XGetWindowAttributes(display, handle, &attributes)) { XCloseDisplay(display); return false; }
    const auto managerName = "_NET_WM_CM_S" + std::to_string(XScreenNumberOfScreen(attributes.screen));
    const Atom manager = XInternAtom(display, managerName.c_str(), False);
    const Atom opacity = XInternAtom(display, "_NET_WM_WINDOW_OPACITY", False);
    const bool composited = XGetSelectionOwner(display, manager) != None;
    if (ghosted && composited) {
        unsigned long value = static_cast<unsigned long>(double(alpha) * 0xffffffffUL);
        XChangeProperty(display, handle, opacity, XA_CARDINAL, 32, PropModeReplace,
                        reinterpret_cast<unsigned char*>(&value), 1);
    } else if (!ghosted) XDeleteProperty(display, handle, opacity);
    XCloseDisplay(display);
    return !ghosted || composited;
#else
    return false;
#endif
}

void moveWindowToTabDrop(TabWindowHandle handle) {
    if (!handle) return;
#ifdef _WIN32
    const HWND window = reinterpret_cast<HWND>(handle);
    POINT pointer{};
    RECT frame{};
    if (!window || !GetCursorPos(&pointer) || !GetWindowRect(window, &frame)) return;
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    const auto targetMonitor = MonitorFromPoint(pointer, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(targetMonitor, &monitor)) return;
    const auto& work = monitor.rcWork;
    const float scale = GetDpiForWindow(window) / 96.f;
    const auto target = tabDropWindowFrame({float(pointer.x), float(pointer.y)},
        {float(frame.right - frame.left), float(frame.bottom - frame.top)},
        {float(work.left), float(work.top), float(work.right - work.left), float(work.bottom - work.top)},
        12 * scale, 26 * scale);
    if (IsZoomed(window)) ShowWindow(window, SW_RESTORE);
    SetWindowPos(window, nullptr, int(std::lround(target.x)), int(std::lround(target.y)),
                 int(std::lround(target.w)), int(std::lround(target.h)), SWP_NOZORDER | SWP_NOACTIVATE);
#elif defined(__linux__)
    Display* display = XOpenDisplay(nullptr);
    if (!display) return;
    const Window window = handle;
    XWindowAttributes frame{};
    if (window != None && window != PointerRoot && XGetWindowAttributes(display, window, &frame)) {
        Window root{}, child{};
        int x{}, y{}, localX{}, localY{};
        unsigned int mask{};
        if (XQueryPointer(display, frame.root, &root, &child, &x, &y, &localX, &localY, &mask)) {
            const auto ext = readGtkFrameExtents(display, window);
            const float scale = readLinuxDisplayScale(display);
            const float contentW = float(std::max(1, frame.width - ext.left - ext.right));
            const float contentH = float(std::max(1, frame.height - ext.top - ext.bottom));
            const auto target = tabDropWindowFrame({float(x), float(y)}, {contentW, contentH},
                {0, 0, float(WidthOfScreen(frame.screen)), float(HeightOfScreen(frame.screen))},
                12.f * scale, 26.f * scale);
            XMoveResizeWindow(display, window,
                              int(std::lround(target.x)) - ext.left,
                              int(std::lround(target.y)) - ext.top,
                              unsigned(std::lround(target.w)) + unsigned(ext.left + ext.right),
                              unsigned(std::lround(target.h)) + unsigned(ext.top + ext.bottom));
        }
    }
    XCloseDisplay(display);
#endif
}

} // namespace safarium
