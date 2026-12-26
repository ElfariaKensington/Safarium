#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#if defined(_WIN32) && defined(__GLIBCXX__)
#include <windows.h>
#endif

namespace safarium::site_storage {
inline std::string domain(std::string value) {
    value.erase(0,value.find_first_not_of('.'));
    for (char& ch : value) if (ch >= 'A' && ch <= 'Z') ch += 'a'-'A';
    return value;
}

inline bool matches(std::string_view host, std::string_view target) {
    return !target.empty() && (host == target || (host.size() > target.size() &&
        host.ends_with(target) && host[host.size()-target.size()-1] == '.'));
}

// Chromium keeps its storage files open. Follow the bridge's two-stage
// deletion, leaving the marker in place when a locked file needs another try.
namespace fs = std::filesystem;
inline constexpr char marker[] = "ClearSiteStorageOnLaunch";

inline bool removeTree(const fs::path& profile, const fs::path& relative) {
    std::error_code ec;
    auto path = profile;
    for (const auto& component : relative) {
        if (component == ".." || component.has_root_path()) return false;
        path /= component;
        auto status = fs::symlink_status(path,ec);
        if (status.type() == fs::file_type::not_found) return true;
        if (ec || fs::is_symlink(status)) return false;
#if defined(_WIN32) && defined(__GLIBCXX__)
        const auto attributes = GetFileAttributesW(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
#endif
    }
#if defined(_WIN32) && defined(__GLIBCXX__)
    // With a FILE_SHARE_DELETE handle still open, a removed file can stay
    // visible to libstdc++'s remove_all indefinitely. Visit each entry once
    // and leave a busy directory for the next launch.
    if (fs::is_directory(path, ec)) {
        for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec))
            if (!removeTree(path, it->path().filename())) return false;
    }
    if (ec) return false;
    fs::remove(path, ec);
#else
    fs::remove_all(path,ec);
#endif
    return !ec;
}

inline bool schedule(const fs::path& profile) {
    std::error_code ec;
    if (profile.empty() || fs::is_symlink(profile,ec) || !fs::is_directory(profile,ec)) return false;
    const auto file = profile/marker;
    if (!fs::exists(file,ec)) {
        if (fs::is_symlink(fs::symlink_status(file,ec))) return false;
        std::ofstream out(file);
        out << '1';
        out.close();
        if (!out) return false;
    } else if (fs::is_symlink(file,ec) || !fs::is_regular_file(file,ec)) return false;
    for (auto name : {"Default/Cache","Default/Code Cache","Default/GPUCache","Default/Service Worker/CacheStorage","Cache"})
        removeTree(profile,name);
    return true;
}

inline bool resume(const fs::path& profile) {
    const auto file = profile/marker;
    std::error_code ec;
    if (!fs::exists(file,ec)) return !ec;
    if (fs::is_symlink(profile,ec) || fs::is_symlink(file,ec) || !fs::is_regular_file(file,ec)) return false;
    if (std::ifstream(file).get() != '1') return false;
    bool ok = true;
    for (auto base : {"Default",""}) {
        for (auto name : {"Local Storage","IndexedDB","Session Storage","File System","databases",
                          "Service Worker","Storage","shared_proto_db","Shared Dictionary","Cache","Code Cache","GPUCache"})
            if (!removeTree(profile,fs::path(base)/name)) ok = false;
        // Chromium also ships SQLite-backed DOM storage. Its database names
        // have no spaces. Remove any journals before retiring the marker.
        for (const std::string name : {"LocalStorage", "SessionStorage"})
            for (auto suffix : {"", "-wal", "-shm", "-journal"})
                if (!removeTree(profile, fs::path(base) / (name + suffix))) ok = false;
    }
    return ok && fs::remove(file,ec);
}
} // namespace safarium::site_storage
