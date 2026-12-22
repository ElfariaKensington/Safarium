#include "devtools_window.hpp"
#include "safarium_metrics.hpp"
#include <algorithm>
#include <cmath>
#include <iterator>
#include <string_view>

#ifdef _WIN32
#include <windows.h>
#include <windowsx.h>
#include <objidl.h>
#include <gdiplus.h>
#include <dwmapi.h>
#include <commctrl.h>
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "comctl32.lib")
#elif defined(__linux__)
#include <X11/Xlib.h>
#endif

namespace safarium {


#ifdef _WIN32
namespace {

constexpr wchar_t kInspectorHostClass[] = L"SafariumInspectorWindow";
constexpr wchar_t kShadowKey[] = L"SafariumInspectorShadow";
constexpr float kTitlebarHeight = 34.f;
constexpr float kLightDiameter = 14.f;
constexpr float kLightSpacing = 23.f;
constexpr float kLightX = 10.f;

float windowScale(HWND window) {
    return std::max(1.f, GetDpiForWindow(window) / 96.f);
}

int titlebarHeight(HWND window) {
    return int(std::lround(kTitlebarHeight * windowScale(window)));
}

// A custom round region suppresses the normal DWM frame shadow. Keep the
// alpha outside the client in a click-through sibling directly below it.
void syncInspectorShadow(HWND host) {
    auto shadow = reinterpret_cast<HWND>(GetPropW(host, kShadowKey));
    if (!IsWindow(shadow)) return;
    if (!IsWindowVisible(host) || IsZoomed(host) || IsIconic(host)) {
        if (IsWindowVisible(shadow)) ShowWindow(shadow, SW_HIDE);
        return;
    }
    RECT frame{}, previous{};
    if (!GetWindowRect(host, &frame)) return;
    const float scale = windowScale(host);
    const int pad = int(std::ceil(60 * scale));
    SIZE size{frame.right - frame.left + 2 * pad, frame.bottom - frame.top + 2 * pad};
    POINT origin{frame.left - pad, frame.top - pad};
    GetWindowRect(shadow, &previous);
    if (previous.right - previous.left != size.cx || previous.bottom - previous.top != size.cy) {
        BITMAPINFO info{};
        info.bmiHeader = {sizeof(BITMAPINFOHEADER), size.cx, -size.cy, 1, 32, BI_RGB};
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        if (!dc) return;
        HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bitmap) { DeleteDC(dc); return; }
        auto old = SelectObject(dc, bitmap);
        const int corner = int(std::lround(Metrics::kWindowCornerRadius * scale));
        const int extent = std::min<int>(pad + corner, std::min(size.cx, size.cy) / 2);
        // Mirror the corners and repeat straight spans. Moving the window
        // reuses this surface without recomputing the falloff.
        // The two soft edges are the integrals of a narrow contact blur
        // and a broader, lower cast shadow. Keep the upper edge light.
        const int offset = int(std::round(11 * scale));
        const int contact = int(std::round(2 * scale));
        for (int y = 0; y < size.cy; ++y) {
            auto* row = static_cast<DWORD*>(bits) + size_t(y) * size.cx;
            if (y > extent + offset && y < size.cy - extent + contact) {
                std::copy_n(row - size.cx, size.cx, row);
                continue;
            }
            auto side = [&](int shift) {
                const int sy = std::min(y - shift, int(size.cy) - 1 - y + shift);
                return float(std::max(0, extent - sy));
            };
            const float castY = side(offset), contactY = side(contact);
            for (int x = 0; x <= extent; ++x) {
                const float dx = float(extent - x);
                auto blur = [&](float dy, float sigma) {
                    const auto d = (std::sqrt(dx*dx + dy*dy) - corner) / scale;
                    return .5f * std::erfc(d / (1.414214f * sigma));
                };
                const auto alpha = DWORD(std::lround(60 * blur(castY, 17) + 18 * blur(contactY, 2.5f)));
                row[x] = row[size.cx - 1 - x] = alpha << 24;
            }
            if (size.cx > 2 * extent)
                std::fill(row + extent, row + size.cx - extent, row[extent]);
        }
        POINT zero{};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(shadow, nullptr, &origin, &size, dc, &zero, 0, &blend, ULW_ALPHA);
        SelectObject(dc, old);
        DeleteObject(bitmap);
        DeleteDC(dc);
    }
    SetWindowPos(shadow, host, origin.x, origin.y, 0, 0,
                 SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSIZE | SWP_SHOWWINDOW);
}

int trafficLightAt(HWND window, POINT point) {
    const float scale = windowScale(window);
    const float x = point.x / scale, y = point.y / scale;
    const float top = (kTitlebarHeight - kLightDiameter) / 2;
    for (int i = 0; i < 3; ++i) {
        const float left = kLightX + i * kLightSpacing;
        if (x >= left - 3 && x <= left + kLightDiameter + 3 &&
            y >= top - 3 && y <= top + kLightDiameter + 3) return i;
    }
    return -1;
}

void repaintTitlebar(HWND window) {
    RECT title{};
    GetClientRect(window, &title);
    title.bottom = titlebarHeight(window);
    InvalidateRect(window, &title, FALSE);
}

void paintInspectorTitlebar(HWND window, const DevToolsWindowState& state) {
    const struct GraphicsLifetime {
        ULONG_PTR token = 0;
        GraphicsLifetime() { Gdiplus::GdiplusStartupInput input; Gdiplus::GdiplusStartup(&token, &input, nullptr); }
        ~GraphicsLifetime() { if (token) Gdiplus::GdiplusShutdown(token); }
    } gdiplus;
    PAINTSTRUCT paint{};
    HDC context = BeginPaint(window, &paint);
    RECT client{};
    GetClientRect(window, &client);
    const auto backdrop = state.darkMode ? Gdiplus::Color(0xff242424) : Gdiplus::Color(0xfff5f5f5);
    if (gdiplus.token) {
        const int height = titlebarHeight(window);
        Gdiplus::Bitmap buffer(std::max(1L, client.right), height, PixelFormat32bppPARGB);
        Gdiplus::Graphics graphics(&buffer);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::SolidBrush background(backdrop);
        graphics.FillRectangle(&background, 0, 0, int(client.right), height);
        const float scale = windowScale(window);
        const float top = (kTitlebarHeight - kLightDiameter) / 2;
        const bool active = GetForegroundWindow() == window || state.hoveredLight >= 0;
        const unsigned colors[] = {0xffff655a, 0xffffba20, 0xff55ce21};
        const unsigned inactive = state.darkMode ? 0xff535357 : 0xffe9e9eb;
        for (int i = 0; i < 3; ++i) {
            const float left = (kLightX + i * kLightSpacing) * scale;
            const float y = top * scale, diameter = kLightDiameter * scale;
            Gdiplus::Color fill(active ? colors[i] : inactive);
            if (state.pressedLight == i) fill = Gdiplus::Color(255, BYTE(fill.GetR() * .77f),
                                                             BYTE(fill.GetG() * .77f), BYTE(fill.GetB() * .77f));
            Gdiplus::SolidBrush brush(fill);
            graphics.FillEllipse(&brush, left, y, diameter, diameter);
            Gdiplus::Pen border(Gdiplus::Color(42, 0, 0, 0), scale * .5f);
            graphics.DrawEllipse(&border, left + scale*.25f, y + scale*.25f,
                                 diameter - scale*.5f, diameter - scale*.5f);
            if (state.hoveredLight < 0) continue;
            const float cx = left + diameter/2, cy = y + diameter/2, g = 2.8f*scale;
            Gdiplus::Pen glyph(Gdiplus::Color(150, 0, 0, 0), scale * 1.05f);
            if (i == 0) {
                graphics.DrawLine(&glyph, cx-g, cy-g, cx+g, cy+g);
                graphics.DrawLine(&glyph, cx-g, cy+g, cx+g, cy-g);
            } else if (i == 1) graphics.DrawLine(&glyph, cx-g, cy, cx+g, cy);
            else {
                graphics.DrawLine(&glyph, cx-g, cy+g, cx+g, cy-g);
                graphics.DrawLine(&glyph, cx, cy-g, cx+g, cy-g);
                graphics.DrawLine(&glyph, cx-g, cy, cx-g, cy+g);
            }
        }
        Gdiplus::FontFamily family(L"Segoe UI Semibold");
        Gdiplus::Font font(&family, 13.f * scale, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::StringFormat format;
        format.SetAlignment(Gdiplus::StringAlignmentCenter);
        format.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        Gdiplus::SolidBrush title(state.darkMode ? Gdiplus::Color(0xffeeeeee) : Gdiplus::Color(0xff3c3c43));
        const float margin = 84.f * scale;
        Gdiplus::RectF titleBounds(margin, 0.f, std::max(0.f, client.right - 2*margin), kTitlebarHeight*scale);
        graphics.DrawString(L"Web Inspector", -1, &font, titleBounds, &format, &title);
        Gdiplus::Pen separator(state.darkMode ? Gdiplus::Color(0xff3d3d3d) : Gdiplus::Color(0xffd8d8d8));
        graphics.DrawLine(&separator, 0.f, float(titlebarHeight(window)-1), float(client.right), float(titlebarHeight(window)-1));
        graphics.Flush(Gdiplus::FlushIntentionSync);
        Gdiplus::Graphics target(context);
        target.DrawImage(&buffer, 0, 0, int(client.right), height);
    } else FillRect(context, &paint.rcPaint, GetSysColorBrush(COLOR_WINDOW));
    EndPaint(window, &paint);
}

HWND inspectorRoot(const DevToolsWindowState& state) {
    return reinterpret_cast<HWND>(state.root);
}

HWND inspectorHost(const DevToolsWindowState& state) {
    return reinterpret_cast<HWND>(state.separateHost);
}

int resizeBorder(HWND window) {
    return IsZoomed(window) ? 0 : std::max(4, int(std::lround(5.f * windowScale(window))));
}

struct InspectorWindowDrag {
    HWND window = nullptr;
    POINT origin{};
    RECT frame{};
    LRESULT hit = HTNOWHERE;
};
thread_local InspectorWindowDrag inspectorDrag;

void moveInspectorWindow(HWND window) {
    POINT point{};
    GetCursorPos(&point);
    const int dx = point.x - inspectorDrag.origin.x, dy = point.y - inspectorDrag.origin.y;
    auto frame = inspectorDrag.frame;
    const auto hit = inspectorDrag.hit;
    if (hit == HTCAPTION) OffsetRect(&frame, dx, dy);
    else {
        const int minWidth = int(360 * windowScale(window)), minHeight = int(260 * windowScale(window));
        if (hit == HTLEFT || hit == HTTOPLEFT || hit == HTBOTTOMLEFT)
            frame.left = std::min(frame.left + dx, frame.right - minWidth);
        if (hit == HTRIGHT || hit == HTTOPRIGHT || hit == HTBOTTOMRIGHT)
            frame.right = std::max(frame.right + dx, frame.left + minWidth);
        if (hit == HTTOP || hit == HTTOPLEFT || hit == HTTOPRIGHT)
            frame.top = std::min(frame.top + dy, frame.bottom - minHeight);
        if (hit == HTBOTTOM || hit == HTBOTTOMLEFT || hit == HTBOTTOMRIGHT)
            frame.bottom = std::max(frame.bottom + dy, frame.top + minHeight);
    }
    SetWindowPos(window, nullptr, frame.left, frame.top, frame.right-frame.left, frame.bottom-frame.top,
                 SWP_NOZORDER | SWP_NOACTIVATE);
}

LRESULT inspectorResizeHit(HWND window, int x, int y) {
    RECT rect{};
    GetWindowRect(window, &rect);
    const int border = resizeBorder(window);
    const bool left = x < rect.left + border, right = x >= rect.right - border;
    const bool top = y < rect.top + border, bottom = y >= rect.bottom - border;
    if (top) return left ? HTTOPLEFT : right ? HTTOPRIGHT : HTTOP;
    if (bottom) return left ? HTBOTTOMLEFT : right ? HTBOTTOMRIGHT : HTBOTTOM;
    if (left) return HTLEFT;
    if (right) return HTRIGHT;
    return HTCLIENT;
}

LRESULT CALLBACK inspectorContentProcedure(HWND window, UINT message, WPARAM wparam,
                                             LPARAM lparam, UINT_PTR id, DWORD_PTR) {
    if (message == WM_NCHITTEST) {
        const auto host = GetAncestor(window, GA_ROOT);
        wchar_t name[64]{};
        if (GetClassNameW(host, name, std::size(name)) &&
            std::wstring_view(name) == kInspectorHostClass &&
            inspectorResizeHit(host, GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)) != HTCLIENT)
            return HTTRANSPARENT;
    } else if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(window, inspectorContentProcedure, id);
    }
    return DefSubclassProc(window, message, wparam, lparam);
}

void updateInspectorCorners(HWND window, DevToolsWindowState& state) {
    if (IsIconic(window)) return;
    RECT frame{};
    if (!GetWindowRect(window, &frame)) return;
    const int width = frame.right - frame.left, height = frame.bottom - frame.top;
    if (width <= 0 || height <= 0) return;
    const int radius = IsZoomed(window) ? 0 : std::clamp(
        int(std::lround(Metrics::kWindowCornerRadius * windowScale(window))),
        0, std::min(width, height) / 2);
    if (radius == state.cornerRadius && (radius == 0 ||
        (width == state.cornerWidth && height == state.cornerHeight))) return;
    HRGN region = radius ? CreateRoundRectRgn(0, 0, width, height, radius*2, radius*2) : nullptr;
    if (radius && !region) return;
    // SetWindowRgn can synchronously dispatch a window-position change.
    // Cache the size first to avoid re-entering this update.
    state.cornerRadius = radius;
    state.cornerWidth = width;
    state.cornerHeight = height;
    if (!SetWindowRgn(window, region, TRUE)) {
        if (region) DeleteObject(region);
        state.cornerRadius = -1;
    }
}

// The actual Web Inspector document occupies a child of the CEF window.
// Position that child at the requested content rectangle and clip the rest
// of Chromium's native widget, including its internally painted caption.
bool fitInspector(HWND window, HWND parent, RECT bounds) {
    HWND contents = FindWindowExW(window, nullptr, L"Chrome_RenderWidgetHostHWND", nullptr);
    RECT frame{}, content{};
    if (!GetWindowRect(window, &frame)) return false;
    const bool hasContents = contents && GetWindowRect(contents, &content) && !IsRectEmpty(&content);
    int left = 0, top = 0, right = 0, bottom = 0;
    if (hasContents) {
        left = std::max(0L, content.left - frame.left);
        top = std::max(0L, content.top - frame.top);
        // The renderer can lag its parent by a frame during a live resize.
        // A stale right/bottom gap is not a new native frame inset.
        right = bottom = left;
    }
    POINT origin{bounds.left, bounds.top};
    ClientToScreen(parent, &origin);
    const int width = std::max(1L, bounds.right - bounds.left);
    const int height = std::max(1L, bounds.bottom - bounds.top);
    // Chromium lays out in whole DIPs. Round the backing child outward
    // and clip to the exact requested pixels, including odd-sized hosts.
    const double scale = GetDpiForWindow(parent) / 96.0;
    auto backingSize = [scale](int size) {
        return scale > 1 ? int(std::ceil(std::ceil(size / scale) * scale)) : size;
    };
    const int outerWidth = backingSize(width + left + right);
    const int outerHeight = backingSize(height + top + bottom);
    const RECT desired{origin.x - left, origin.y - top,
                       origin.x - left + outerWidth, origin.y - top + outerHeight};
    if (!EqualRect(&frame, &desired) &&
        !SetWindowPos(window, nullptr, bounds.left - left, bounds.top - top,
                      outerWidth, outerHeight, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS))
        return false;
    RECT wanted{};
    if (hasContents) wanted = {left, top, left + width, top + height};
    RECT current{};
    if (!GetWindowRgnBox(window, &current) || !EqualRect(&current, &wanted)) {
        if (HRGN clip = CreateRectRgn(wanted.left, wanted.top, wanted.right, wanted.bottom)) {
            if (!SetWindowRgn(window, clip, TRUE)) DeleteObject(clip);
        }
    }
    return hasContents;
}

bool fitSeparateInspector(DevToolsWindowState& state) {
    const auto host = inspectorHost(state);
    const auto root = inspectorRoot(state);
    if (!IsWindow(host) || !IsWindow(root) || GetParent(root) != host || IsIconic(host)) return false;
    RECT bounds{};
    GetClientRect(host, &bounds);
    bounds.top = titlebarHeight(host);
    // The child touches the edge. Let resize hits pass through its HWNDs
    // to the native host without reserving visible padding around the page.
    SetWindowSubclass(root, inspectorContentProcedure, 2, 0);
    if (auto renderer = FindWindowExW(root, nullptr, L"Chrome_RenderWidgetHostHWND", nullptr))
        SetWindowSubclass(renderer, inspectorContentProcedure, 2, 0);
    return fitInspector(root, host, bounds);
}

LRESULT CALLBACK inspectorHostProcedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* state = reinterpret_cast<DevToolsWindowState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        auto* creation = reinterpret_cast<CREATESTRUCTW*>(lparam);
        state = static_cast<DevToolsWindowState*>(creation->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
    }
    switch (message) {
    case WM_WINDOWPOSCHANGED: {
        const auto result = DefWindowProcW(window, message, wparam, lparam);
        syncInspectorShadow(window);
        return result;
    }
    case WM_PAINT:
        if (state) { paintInspectorTitlebar(window, *state); return 0; }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_NCCALCSIZE:
        return 0;
    case WM_NCHITTEST: {
        const int x = GET_X_LPARAM(lparam), y = GET_Y_LPARAM(lparam);
        const auto resize = inspectorResizeHit(window, x, y);
        if (resize != HTCLIENT) return resize;
        POINT point{x,y};
        ScreenToClient(window, &point);
        if (point.y < titlebarHeight(window) && trafficLightAt(window, point) < 0) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_NCLBUTTONDOWN:
        if (wparam == HTCAPTION || (wparam >= HTLEFT && wparam <= HTBOTTOMRIGHT)) {
            if (IsZoomed(window)) break;
            inspectorDrag.window = window;
            inspectorDrag.hit = LRESULT(wparam);
            GetCursorPos(&inspectorDrag.origin);
            GetWindowRect(window, &inspectorDrag.frame);
            SetCapture(window);
            return 0;
        }
        break;
    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
        const float scale = windowScale(window);
        info->ptMinTrackSize = {LONG(360 * scale), LONG(260 * scale)};
        MONITORINFO monitor{sizeof(MONITORINFO)};
        if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) {
            info->ptMaxPosition = {monitor.rcWork.left-monitor.rcMonitor.left, monitor.rcWork.top-monitor.rcMonitor.top};
            info->ptMaxSize = {monitor.rcWork.right-monitor.rcWork.left, monitor.rcWork.bottom-monitor.rcWork.top};
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (inspectorDrag.window == window) {
            moveInspectorWindow(window);
            return 0;
        }
        if (state) {
            const int light = trafficLightAt(window, {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)});
            if (light != state->hoveredLight) { state->hoveredLight = light; repaintTitlebar(window); }
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window, 0};
            TrackMouseEvent(&track);
        }
        break;
    case WM_MOUSELEAVE:
    case WM_NCMOUSEMOVE:
        if (state && state->hoveredLight >= 0) { state->hoveredLight = -1; repaintTitlebar(window); }
        break;
    case WM_LBUTTONDOWN:
        if (state) {
            const int light = trafficLightAt(window, {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)});
            if (light >= 0) {
                state->pressedLight = light;
                SetCapture(window);
                repaintTitlebar(window);
                return 0;
            }
        }
        break;
    case WM_LBUTTONUP:
        if (inspectorDrag.window == window) {
            inspectorDrag = {};
            ReleaseCapture();
            return 0;
        }
        if (state && state->pressedLight >= 0) {
            const int pressed = state->pressedLight;
            const int light = trafficLightAt(window, {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)});
            state->pressedLight = -1;
            ReleaseCapture();
            repaintTitlebar(window);
            if (pressed == light) {
                if (light == 0) PostMessageW(window, WM_CLOSE, 0, 0);
                else if (light == 1) ShowWindow(window, SW_MINIMIZE);
                else ShowWindow(window, IsZoomed(window) ? SW_RESTORE : SW_MAXIMIZE);
            }
            return 0;
        }
        break;
    case WM_CAPTURECHANGED:
        if (inspectorDrag.window == window) inspectorDrag = {};
        if (state && state->pressedLight >= 0) { state->pressedLight = -1; repaintTitlebar(window); }
        break;
    case WM_ACTIVATE:
        repaintTitlebar(window);
        break;
    case WM_NCLBUTTONDBLCLK:
        if (wparam == HTCAPTION) { ShowWindow(window, IsZoomed(window) ? SW_RESTORE : SW_MAXIMIZE); return 0; }
        break;
    case WM_SIZE:
        if (state && wparam != SIZE_MINIMIZED) {
            updateInspectorCorners(window, *state);
            fitSeparateInspector(*state);
            repaintTitlebar(window);
        }
        return 0;
    case WM_DPICHANGED: {
        const auto* rect = reinterpret_cast<RECT*>(lparam);
        SetWindowPos(window, nullptr, rect->left, rect->top, rect->right - rect->left,
                     rect->bottom - rect->top, SWP_NOZORDER | SWP_NOACTIVATE);
        if (state) {
            updateInspectorCorners(window, *state);
            fitSeparateInspector(*state);
            repaintTitlebar(window);
        }
        return 0;
    }
    case WM_CLOSE:
        if (state && IsWindow(inspectorRoot(*state))) {
            PostMessageW(inspectorRoot(*state), WM_CLOSE, 0, 0);
            return 0;
        }
        break;
    case WM_SETFOCUS:
        if (state && IsWindow(inspectorRoot(*state))) SetFocus(inspectorRoot(*state));
        return 0;
    case WM_NCDESTROY:
        if (auto shadow = reinterpret_cast<HWND>(RemovePropW(window, kShadowKey)); IsWindow(shadow))
            DestroyWindow(shadow);
        if (inspectorDrag.window == window) inspectorDrag = {};
        SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        break;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

HWND createInspectorHost(DevToolsWindowState& state, HWND owner) {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&inspectorHostProcedure), &module);
    WNDCLASSW wc{};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = inspectorHostProcedure;
    wc.hInstance = module;
    wc.lpszClassName = kInspectorHostClass;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.hIcon = LoadIconW(module, MAKEINTRESOURCEW(1));
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return nullptr;
    const auto frame = state.originalFrame;
    auto host = CreateWindowExW(WS_EX_TOOLWINDOW, kInspectorHostClass, L"Web Inspector",
                           WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                           int(frame.x), int(frame.y), std::max(360, int(frame.w)),
                           std::max(260, int(frame.h)), owner, nullptr, module, &state);
    if (host) {
        const DWORD corners = DWMWCP_DONOTROUND;
        DwmSetWindowAttribute(host, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
        const DWORD borderColor = DWMWA_COLOR_NONE;
        DwmSetWindowAttribute(host, DWMWA_BORDER_COLOR, &borderColor, sizeof(borderColor));
        auto shadow = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
                                     L"STATIC", nullptr, WS_POPUP, 0, 0, 0, 0, owner, nullptr, module, nullptr);
        if (shadow && !SetPropW(host, kShadowKey, shadow)) DestroyWindow(shadow);
        state.cornerRadius = -1;
        updateInspectorCorners(host, state);
    }
    return host;
}

void destroyInspectorHost(DevToolsWindowState& state) {
    if (auto host = inspectorHost(state); IsWindow(host)) {
        // Preserve the restored tool-window rectangle across a dock cycle.
        // GetWindowRect on an iconic host contains the minimized sentinel.
        WINDOWPLACEMENT placement{sizeof(WINDOWPLACEMENT)};
        if (GetWindowPlacement(host, &placement) && !IsRectEmpty(&placement.rcNormalPosition)) {
            const auto& frame = placement.rcNormalPosition;
            state.originalFrame = {float(frame.left), float(frame.top), float(frame.right-frame.left),
                                   float(frame.bottom-frame.top)};
        }
        state.hoveredLight = state.pressedLight = -1;
        state.separateHost = 0;
        DestroyWindow(host);
    }
}

void attachInspector(HWND root, HWND parent, uintptr_t originalStyle) {
    if (GetParent(root) == parent && (GetWindowLongPtrW(root, GWL_STYLE) & WS_CHILD)) return;
    ShowWindow(root, SW_HIDE);
    SetWindowLongPtrW(root, GWL_STYLE, (originalStyle & ~(WS_POPUP | WS_CAPTION | WS_THICKFRAME |
        WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_VISIBLE)) | WS_CHILD);
    SetParent(root, parent);
    SetWindowPos(root, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

} // namespace

void releaseNativeDevToolsWindow(DevToolsWindowState& state) {
    if (auto host = inspectorHost(state); IsWindow(host)) {
        const auto root = inspectorRoot(state);
        if (IsWindow(root) && GetParent(root) == host) {
            ShowWindow(root, SW_HIDE);
            SetParent(root, nullptr);
        }
        destroyInspectorHost(state);
    }
}

void setNativeDevToolsDarkMode(DevToolsWindowState& state, bool dark) {
    if (state.darkMode == dark) return;
    state.darkMode = dark;
    if (auto host = inspectorHost(state); IsWindow(host)) InvalidateRect(host, nullptr, FALSE);
}

void focusNativeDevToolsWindow(const DevToolsWindowState& state) {
    const auto root = inspectorRoot(state);
    if (!IsWindow(root)) return;
    if (auto host = inspectorHost(state); IsWindow(host) && IsIconic(host)) ShowWindow(host, SW_RESTORE);
    SetForegroundWindow(GetAncestor(root, GA_ROOT));
    if (HWND contents = FindWindowExW(root, nullptr, L"Chrome_RenderWidgetHostHWND", nullptr))
        SetFocus(contents);
    else SetFocus(root);
}

bool nativeDevToolsWindowFocused(const DevToolsWindowState& state) {
    const auto root = inspectorRoot(state);
    const auto focus = GetFocus();
    return IsWindow(root) && (focus == root || IsChild(root, focus));
}
#endif

bool layoutNativeDevTools(DevToolsWindowState& state, uintptr_t handle,
                          uintptr_t owner, lg::Rect bounds, bool docked, bool visible) {
#ifdef _WIN32
    auto window = reinterpret_cast<HWND>(handle);
    auto parent = reinterpret_cast<HWND>(owner);
    if (!IsWindow(window)) return false;
    if (state.window != handle) {
        releaseNativeDevToolsWindow(state);
        const bool dark = state.darkMode;
        state = {};
        state.darkMode = dark;
        window = GetAncestor(window, GA_ROOT);
        state.window = handle;
        state.root = reinterpret_cast<uintptr_t>(window);
        state.originalStyle = GetWindowLongPtrW(window, GWL_STYLE);
        RECT frame{};
        GetWindowRect(window, &frame);
        state.originalFrame = {float(frame.left), float(frame.top), float(frame.right-frame.left),
                               float(frame.bottom-frame.top)};
    } else {
        window = inspectorRoot(state);
    }
    if (!docked || !IsWindow(parent)) {
        if (!IsWindow(inspectorHost(state))) {
            auto host = createInspectorHost(state, parent);
            if (!host) return false;
            state.separateHost = reinterpret_cast<uintptr_t>(host);
        }
        const auto host = inspectorHost(state);
        attachInspector(window, host, state.originalStyle);
        state.docked = false;
        state.owner = 0;
        if (visible && IsIconic(host)) return true;
        const bool ready = fitSeparateInspector(state);
        if (visible) {
            if (!IsWindowVisible(window)) ShowWindow(window, SW_SHOWNOACTIVATE);
            if (!IsWindowVisible(host)) ShowWindow(host, SW_SHOWNOACTIVATE);
        } else if (IsWindowVisible(host)) ShowWindow(host, SW_HIDE);
        return ready;
    }
    attachInspector(window, parent, state.originalStyle);
    destroyInspectorHost(state);
    state.docked = true;
    state.owner = owner;
    if (!visible) {
        if (IsWindowVisible(window)) ShowWindow(window, SW_HIDE);
        return true;
    }
    const float scale = std::max(1.f, GetDpiForWindow(parent) / 96.f);
    RECT content{LONG(std::lround(bounds.x*scale)), LONG(std::lround(bounds.y*scale)),
                 LONG(std::lround(bounds.right()*scale)), LONG(std::lround(bounds.bottom()*scale))};
    const bool ready = fitInspector(window, parent, content);
    if (!IsWindowVisible(window)) ShowWindow(window, SW_SHOWNOACTIVATE);
    return ready;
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
