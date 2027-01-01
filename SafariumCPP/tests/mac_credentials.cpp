#include "mac_credential_store.hpp"
#include <iostream>
#include <stdexcept>
#include <fstream>

using namespace safarium::mac_credentials;
void check(bool condition, const char* description) {
    if (!condition) throw std::runtime_error(description);
}

int main() {
    std::string pattern = (fs::temp_directory_path() / "safarium-credentials-XXXXXX").string();
    char* base = ::mkdtemp(pattern.data());
    if (!base) return 1;
    const fs::path dir(base);
    struct Cleanup {
        fs::path dir;
        ~Cleanup() { std::error_code ec; fs::remove_all(dir, ec); }
    } cleanup{dir};
    try {
        #if defined(__APPLE__)
        // This standalone test is not entitled; a production path must be
        // unavailable rather than silently falling back to the given profile.
        check(!protectedPaths(dir.string(), true), "unentitled process fails closed");
#endif
        const Paths p{dir / "Credentials" / "AICredentials.json", dir / "legacy.json"};
        const Paths other{dir / "Credentials" / "other-profile.json", {}};
        check(read(p, "Reader", "openAI") == "", "initial key missing");
        check(write(p, "Reader", "openAI", "dummy-1"), "write private file");
        check(read(p, "Reader", "openAI") == "dummy-1", "read private key");
        check(read(other, "Reader", "openAI") == "", "profile isolation");
        check(write(p, "NotifyMe", "openAI", "dummy-2"), "write second feature");
        check(read(p, "Reader", "openAI") == "dummy-1", "preserve first feature");
        check(write(p, "Reader", "openAI", ""), "delete first key");
        check(read(p, "Reader", "openAI") == "", "deleted key stays deleted");
        check(read(p, "NotifyMe", "openAI") == "dummy-2", "preserve second feature");
        struct stat st{};
        check(::stat(p.file.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600, "file mode");
        check(::stat(p.file.parent_path().c_str(), &st) == 0 &&
              (st.st_mode & 0777) == 0700, "directory mode");

        const Paths migration{dir / "Credentials" / "migration.json", dir / "legacy.json"};
        safarium::Json root = safarium::Json::object();
        root["Reader"]["openAI"] = "dummy-legacy";
        check(saveFile(migration.legacy, root), "create legacy file");
        check(read(migration, "Reader", "openAI") == "dummy-legacy", "migrate legacy key");
        check(!fs::exists(migration.legacy), "remove legacy after migration");
        check(write(migration, "Reader", "openAI", ""), "delete migrated key");
        check(saveFile(migration.legacy, root), "simulate stale legacy file");
        check(read(migration, "Reader", "openAI") == "", "do not resurrect legacy key");

        check(::chmod(p.file.c_str(), 0644) == 0, "make file insecure");
        check(!read(p, "NotifyMe", "openAI"), "reject insecure file");
        check(!write(p, "NotifyMe", "openAI", "replacement"), "do not overwrite insecure file");
        check(::chmod(p.file.c_str(), 0600) == 0, "restore private mode");
        check(read(p, "NotifyMe", "openAI") == "dummy-2", "preserve existing key");
        const Paths corrupt{dir / "Credentials" / "corrupt.json", {}};
        { std::ofstream out(corrupt.file); out << "invalid JSON"; }
        check(::chmod(corrupt.file.c_str(), 0600) == 0, "set corrupt file mode");
        check(!read(corrupt, "Reader", "openAI"), "reject corrupt file");
        check(!write(corrupt, "Reader", "openAI", "replacement"), "do not overwrite corrupt file");
        const Paths symlink{dir / "Credentials" / "symlink.json", {}};
        fs::create_symlink(p.file, symlink.file);
        check(!read(symlink, "NotifyMe", "openAI"), "reject symlink");
        check(!write(symlink, "NotifyMe", "openAI", "replacement"), "do not overwrite symlink");
        check(read(p, "NotifyMe", "openAI") == "dummy-2", "symlink target untouched");
        std::cout << "Credential file tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
