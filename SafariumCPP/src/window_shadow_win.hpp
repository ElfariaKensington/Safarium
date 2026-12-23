#pragma once

#include "safarium_metrics.hpp"
#include <algorithm>
#include <cmath>
#include <windows.h>
#include <commctrl.h>
#pragma comment(lib, "comctl32.lib")

namespace safarium::window_shadow {

inline constexpr wchar_t maskProperty[] = L"SafariumShadowMask";
inline void releaseMask(HWND shadow) {
    if (auto bitmap = RemovePropW(shadow, maskProperty)) DeleteObject(static_cast<HBITMAP>(bitmap));
}

inline HBITMAP createMask(HDC dc, SIZE size, float scale, int pad) {
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), size.cx, -size.cy, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap) return nullptr;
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
    return bitmap;
}

// A custom round region suppresses the normal DWM frame shadow. Keep the
// alpha outside the client in a click-through sibling directly below it.
inline void sync(HWND host, HWND shadow) {
    if (!IsWindow(shadow)) return;
    BYTE alpha = 255;
    DWORD flags = 0;
    if (!GetLayeredWindowAttributes(host, nullptr, &alpha, &flags) || !(flags & LWA_ALPHA)) alpha = 255;
    if (!alpha || !IsWindowVisible(host) || IsZoomed(host) || IsIconic(host)) {
        releaseMask(shadow);
        if (IsWindowVisible(shadow)) ShowWindow(shadow, SW_HIDE);
        return;
    }
    RECT frame{}, previous{};
    if (!GetWindowRect(host, &frame)) return;
    MONITORINFO monitor{sizeof(MONITORINFO)};
    if (GetMonitorInfoW(MonitorFromWindow(host, MONITOR_DEFAULTTONEAREST), &monitor) &&
        EqualRect(&frame, &monitor.rcMonitor)) {
        releaseMask(shadow);
        if (IsWindowVisible(shadow)) ShowWindow(shadow, SW_HIDE);
        return;
    }
    const float scale = std::max(1.f, GetDpiForWindow(host) / 96.f);
    const int pad = int(std::ceil(60 * scale));
    SIZE size{frame.right - frame.left + 2 * pad, frame.bottom - frame.top + 2 * pad};
    POINT origin{frame.left - pad, frame.top - pad};
    GetWindowRect(shadow, &previous);
    const auto previousAlpha = GetPropW(shadow, L"SafariumShadowAlpha");
    const bool resized = previous.right - previous.left != size.cx || previous.bottom - previous.top != size.cy;
    if (resized || reinterpret_cast<UINT_PTR>(previousAlpha) != alpha) {
        HDC dc = CreateCompatibleDC(nullptr);
        if (!dc) return;
        // Reuse the mask while only the source alpha changes. Release
        // the extra bitmap at both endpoints, including cancelled drags.
        auto bitmap = static_cast<HBITMAP>(RemovePropW(shadow, maskProperty));
        if (bitmap && resized) {
            DeleteObject(bitmap);
            bitmap = nullptr;
        }
        if (!bitmap) bitmap = createMask(dc, size, scale, pad);
        if (!bitmap) { DeleteDC(dc); return; }
        auto old = SelectObject(dc, bitmap);
        POINT zero{};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
        if (UpdateLayeredWindow(shadow, nullptr, &origin, &size, dc, &zero, 0, &blend, ULW_ALPHA))
            SetPropW(shadow, L"SafariumShadowAlpha", reinterpret_cast<HANDLE>(UINT_PTR(alpha)));
        SelectObject(dc, old);
        if (alpha == 255 || !SetPropW(shadow, maskProperty, bitmap)) DeleteObject(bitmap);
        DeleteDC(dc);
    }
    SetWindowPos(shadow, host, origin.x, origin.y, 0, 0,
                 SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSIZE | SWP_SHOWWINDOW);
}

inline LRESULT CALLBACK follow(HWND host, UINT msg, WPARAM wp, LPARAM lp,
                               UINT_PTR id, DWORD_PTR data) {
    HWND shadow = reinterpret_cast<HWND>(data);
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(host, follow, id);
        releaseMask(shadow);
        RemovePropW(shadow, L"SafariumShadowAlpha");
        if (IsWindow(shadow)) DestroyWindow(shadow);
    } else if (msg == WM_SHOWWINDOW && !wp) {
        ShowWindow(shadow, SW_HIDE);
    }
    const auto result = DefSubclassProc(host, msg, wp, lp);
    if (msg == WM_WINDOWPOSCHANGED || msg == WM_DPICHANGED)
        sync(host, shadow);
    return result;
}

inline void refresh(HWND host) {
    DWORD_PTR data = 0;
    if (GetWindowSubclass(host, follow, 1, &data)) sync(host, reinterpret_cast<HWND>(data));
}

// Use a sibling at the same ownership level so the shadow can stay behind
// the window, including while another application has focus.
inline void attach(HWND host) {
    DWORD_PTR data = 0;
    if (!host || GetWindowSubclass(host, follow, 1, &data)) return;
    HWND shadow = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
        L"STATIC", nullptr, WS_POPUP, 0, 0, 0, 0, GetWindow(host, GW_OWNER), nullptr,
        GetModuleHandleW(nullptr), nullptr);
    if (!shadow) return;
    if (!SetWindowSubclass(host, follow, 1, reinterpret_cast<DWORD_PTR>(shadow))) {
        DestroyWindow(shadow);
        return;
    }
    sync(host, shadow);
}

} // namespace safarium::window_shadow
