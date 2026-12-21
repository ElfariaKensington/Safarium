#pragma once

#include "bookmark_import.hpp"
#include <functional>
#include <future>
#include <memory>

namespace safarium {

// The profile sheet owns the job. BrowserRuntime callbacks retain it until an
// in-flight installation or rollback completes, even if the sheet closes.
class ExtensionImportJob : public std::enable_shared_from_this<ExtensionImportJob> {
public:
    ExtensionImportJob(std::vector<ImportedExtensionCandidate> candidates,
                       std::shared_ptr<ExtensionRegistryStore> registry,
                       std::function<void()> changed);
    void advance();
    bool finished() const;
    float progress() const;
    const std::string& status() const { return status_; }
    int failures() const { return static_cast<int>(failed_.size()); }
    const std::vector<ImportedExtensionCandidate>& failedCandidates() const { return failed_; }
private:
    struct Package;
    std::vector<ImportedExtensionCandidate> candidates_;
    std::shared_ptr<ExtensionRegistryStore> registry_;
    std::function<void()> changed_;
    std::future<std::shared_ptr<Package>> preparation_;
    std::filesystem::path root_;
    size_t next_ = 0;
    bool awaiting_ = false;
    std::vector<ImportedExtensionCandidate> failed_;
    std::string status_;
    static std::shared_ptr<Package> prepare(const ImportedExtensionCandidate&, const std::filesystem::path& root);
    void completed(bool success);
};

} // namespace safarium
