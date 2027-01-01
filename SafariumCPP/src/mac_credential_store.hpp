#pragma once
#include "json_lite.hpp"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace safarium::mac_credentials {
namespace fs = std::filesystem;

struct Paths {
    fs::path file;
    fs::path legacy;
};

// Implemented in Objective-C++: return no path when the signed app group
// is unavailable. Production builds must never fall back to the profile.
std::optional<Paths> protectedPaths(const std::string& profileDir, bool overrideProfile);

inline bool privateDirectory(const fs::path& path) {
    if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) return false;
    struct stat st{};
    return ::lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
           st.st_uid == ::geteuid() && (st.st_mode & 0777) == 0700;
}

// The lock serializes migration and read-modify-write across app instances.
class Lock {
    int fd_ = -1;
public:
    explicit Lock(const fs::path& path) {
        fd_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd_ < 0) return;
        struct stat st{};
        if (::fstat(fd_, &st) != 0 || !S_ISREG(st.st_mode) ||
            st.st_uid != ::geteuid() || (st.st_mode & 0777) != 0600 ||
            ::flock(fd_, LOCK_EX) != 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
    ~Lock() { if (fd_ >= 0) ::close(fd_); }
    explicit operator bool() const { return fd_ >= 0; }
};

enum class ReadResult { Missing, Valid, Error };
inline ReadResult loadFile(const fs::path& path, Json& root, bool requirePrivate) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? ReadResult::Missing : ReadResult::Error;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid() ||
        (requirePrivate && (st.st_mode & 0777) != 0600)) {
        ::close(fd);
        return ReadResult::Error;
    }
    constexpr size_t maxSize = 1024 * 1024;
    std::string text;
    char buffer[4096];
    for (;;) {
        const auto n = ::read(fd, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || text.size() + static_cast<size_t>(n) > maxSize) {
            ::close(fd);
            return ReadResult::Error;
        }
        if (n == 0) break;
        text.append(buffer, static_cast<size_t>(n));
    }
    ::close(fd);
    return Json::parse(text, root) && root.isObject() ? ReadResult::Valid : ReadResult::Error;
}

inline bool saveFile(const fs::path& path, const Json& root) {
    auto pattern = path.string() + ".tmp-XXXXXX";
    std::vector<char> temp(pattern.begin(), pattern.end());
    temp.push_back('\0');
    // mkstemp creates the file with 0600 before any secret bytes are written.
    const int fd = ::mkstemp(temp.data());
    if (fd < 0) return false;
    if (::fchmod(fd, 0600) != 0) {
        ::close(fd);
        ::unlink(temp.data());
        return false;
    }
    auto* file = ::fdopen(fd, "wb");
    if (!file) {
        ::close(fd);
        ::unlink(temp.data());
        return false;
    }
    const auto text = root.dump(2) + "\n";
    const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    const bool synced = written && std::fflush(file) == 0 && ::fsync(fd) == 0;
    const bool closed = std::fclose(file) == 0;
    if (synced && closed && ::rename(temp.data(), path.c_str()) == 0) return true;
    ::unlink(temp.data());
    return false;
}

// Migrate only the previous JSON store, never Login Keychain. Once a
// protected store exists, legacy data is not read, even after key removal.
inline bool load(const Paths& paths, Json& root) {
    const auto state = loadFile(paths.file, root, true);
    if (state == ReadResult::Valid) return true;
    if (state == ReadResult::Error) return false;
    root = Json::object();
    if (paths.legacy.empty()) return true;
    const auto legacy = loadFile(paths.legacy, root, false);
    if (legacy == ReadResult::Missing) return true;
    if (legacy != ReadResult::Valid || !saveFile(paths.file, root)) return false;
    if (::unlink(paths.legacy.c_str()) == 0 || errno == ENOENT) return true;
    // Keep the original when migration cannot finish; retry on next access.
    ::unlink(paths.file.c_str());
    return false;
}

inline std::optional<std::string> read(const Paths& paths, const char* feature, const char* provider) {
    if (!privateDirectory(paths.file.parent_path())) return {};
    Lock lock(paths.file.string() + ".lock");
    Json root;
    if (!lock || !load(paths, root)) return {};
    return root.get(feature).get(provider).asString();
}

inline bool write(const Paths& paths, const char* feature, const char* provider, const std::string& key) {
    if (!privateDirectory(paths.file.parent_path())) return false;
    Lock lock(paths.file.string() + ".lock");
    Json root;
    if (!lock || !load(paths, root)) return false;
    auto& group = root[feature];
    if (!group.isObject()) group = Json::object();
    if (key.empty()) group.oval.erase(provider);
    else group[provider] = key;
    return saveFile(paths.file, root);
}
} // namespace safarium::mac_credentials
