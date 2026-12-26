#pragma once
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace safarium {

// Match SXBrowserTab's browser-owned schemes. Never hand a path, script or
// internal page to a desktop launcher, even if a handler is registered.
inline std::string appLinkScheme(std::string_view url) {
    if (url.starts_with("https:") || url.starts_with("http:") || url.size() > 32768) return {};
    const auto colon = url.find(':');
    if (colon == url.npos || colon < 2 || colon + 1 == url.size()) return {};
    std::string scheme(url.substr(0, colon));
    for (auto& c : scheme) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '+' && c != '-' && c != '.')
            return {};
    }
    if (scheme.front() < 'a' || scheme.front() > 'z') return {};
    for (auto internal : {"http", "https", "file", "ftp", "ws", "wss", "about", "data", "javascript",
                          "vbscript", "blob", "filesystem", "view-source", "chrome", "chrome-extension",
                          "chrome-error", "chrome-untrusted", "devtools", "safarium", "shell", "res"})
        if (scheme == internal) return {};
    for (unsigned char c : url)
        if (c <= 0x20 || c == 0x7f || c == '\\' || c == '"') return {};
    return scheme;
}

struct AppLinkTarget {
    std::string name;
    std::function<bool()> open;
};

// Resolution never launches anything. The window retains the exact URL and
// selected application only for the lifetime of the confirmation.
std::optional<AppLinkTarget> resolveAppLink(const std::string& scheme, const std::string& url);

} // namespace safarium
