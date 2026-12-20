#pragma once
#include "extension_import_job.hpp"
#include <future>

namespace safarium {

class LocalExtensionInstall {
public:
    LocalExtensionInstall(std::filesystem::path source, bool archive,
                          std::shared_ptr<ExtensionRegistryStore> registry, std::function<void()> changed);
    void advance();
    bool finished() const { return finished_; }
    const std::string& error() const { return error_; }
private:
    struct Prepared;
    std::shared_ptr<Prepared> prepared_;
    std::future<std::shared_ptr<Prepared>> preparing_;
    std::shared_ptr<ExtensionImportJob> job_;
    std::shared_ptr<ExtensionRegistryStore> registry_;
    std::function<void()> changed_;
    std::string error_;
    bool finished_ = false;
    static std::shared_ptr<Prepared> prepare(const std::filesystem::path&, bool,
                                            const std::vector<InstalledExtension>&);
};

bool managedExtensionDirectory(const std::filesystem::path& path);
bool removeLocalExtensionStorage(const std::string& id);

} // namespace safarium
