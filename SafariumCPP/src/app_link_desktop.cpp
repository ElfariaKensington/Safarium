#include "app_link.hpp"

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include <shlwapi.h>
#else
#include <gio/gio.h>
#include <memory>
#endif

namespace safarium {
#ifdef _WIN32
static std::wstring association(const std::wstring& scheme, ASSOCSTR property) {
    DWORD size = 0;
    if (AssocQueryStringW(ASSOCF_IS_PROTOCOL, property, scheme.c_str(), nullptr, nullptr, &size) != S_FALSE ||
        size < 2) return {};
    std::wstring value(size, L'\0');
    if (AssocQueryStringW(ASSOCF_IS_PROTOCOL, property, scheme.c_str(), nullptr, value.data(), &size) != S_OK)
        return {};
    value.resize(size - 1);
    return value;
}

std::optional<AppLinkTarget> resolveAppLink(const std::string& scheme, const std::string& url) {
    std::wstring protocol(scheme.begin(), scheme.end());
    auto exe = association(protocol, ASSOCSTR_EXECUTABLE);
    if (exe.empty()) return {};
    std::wstring self(32768, L'\0');
    if (!GetModuleFileNameW(nullptr, self.data(), DWORD(self.size())) || !_wcsicmp(exe.c_str(), self.c_str())) return {};
    auto label = association(protocol, ASSOCSTR_FRIENDLYAPPNAME);
    if (label.empty()) label = PathFindFileNameW(exe.c_str());
    std::string name(label.size() * 4, '\0');
    int length = WideCharToMultiByte(CP_UTF8, 0, label.data(), int(label.size()), name.data(),
                                     int(name.size()), nullptr, nullptr);
    if (!length) return {};
    name.resize(length);
    std::wstring link(url.size(), L'\0');
    length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, url.data(), int(url.size()), link.data(), int(link.size()));
    if (!length) return {};
    link.resize(length);
    return AppLinkTarget{name, [protocol, exe, link] {
        // A changed association needs a new confirmation.
        if (association(protocol, ASSOCSTR_EXECUTABLE) != exe) return false;
        return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", link.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
    }};
}
#else
std::optional<AppLinkTarget> resolveAppLink(const std::string& scheme, const std::string& url) {
    auto* handler = g_app_info_get_default_for_uri_scheme(scheme.c_str());
    if (!handler) return {};
    std::shared_ptr<GAppInfo> app(handler, g_object_unref);
    if (!g_app_info_supports_uris(app.get())) return {};
    const char* name = g_app_info_get_display_name(app.get());
    const char* exe = g_app_info_get_executable(app.get());
    if (!name || !*name || !exe) return {};
    const std::string_view path(exe);
    if (path.substr(path.rfind('/') + 1) == "Safarium") return {};
    return AppLinkTarget{name, [app, url] {
        GList item{const_cast<char*>(url.c_str()), nullptr, nullptr};
        return g_app_info_launch_uris(app.get(), &item, nullptr, nullptr) != FALSE;
    }};
}
#endif
} // namespace safarium
