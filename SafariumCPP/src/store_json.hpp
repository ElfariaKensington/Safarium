#pragma once
#include "json_lite.hpp"
#include <cstdio>
#include <filesystem>
#include <random>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace safarium {

// Keep the previous store until the new file has been written and closed.
// A sibling file allows a single rename even on a separate profile volume.
inline bool saveStoreJson(const std::string& path, const Json& value, int indent = 2) {
    namespace fs = std::filesystem;
    const auto text = value.dump(indent) + "\n";
    const auto temporary = path + ".tmp-" + std::to_string(std::random_device{}());
    std::error_code ec;
#ifdef _WIN32
    auto* file = std::fopen(temporary.c_str(), "wbx");
    if (!file) return false;
#else
    // Replacing a private store must not make it readable by other accounts.
    struct stat previous{};
    const auto mode = ::stat(path.c_str(), &previous) == 0 && S_ISREG(previous.st_mode)
        ? previous.st_mode & 0777 : 0600;
    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0) return false;
    auto* file = ::fdopen(fd, "wb");
    if (!file) {
        ::close(fd);
        fs::remove(temporary, ec);
        return false;
    }
#endif
    const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
    const bool closed = std::fclose(file) == 0;
    if (written && closed) {
        fs::rename(temporary, path, ec);
        if (!ec) return true;
    }
    fs::remove(temporary, ec);
    return false;
}

} // namespace safarium
