#pragma once
#include "described_extension.hpp"
#include "browsing_stores.hpp"
#include <filesystem>
#include <functional>
#include <memory>

namespace safarium {

// The caller supplies the user-reviewed draft and selected site permissions.
class DescribedExtensionInstallation {
public:
    using Completion = std::function<void(bool success, std::string extensionIDOrError)>;
    static std::optional<DescribedExtensionDraft> read(const std::filesystem::path& directory);
    static bool write(const DescribedExtensionDraft& draft, const std::filesystem::path& directory, std::string* error = nullptr);
    static void install(DescribedExtensionDraft draft, std::optional<std::string> replacingID,
                        std::shared_ptr<ExtensionRegistryStore> registry, Completion completion);
    static void remove(const DescribedExtensionDraft& draft, const std::string& extensionID,
                       std::shared_ptr<ExtensionRegistryStore> registry, Completion completion);
};

} // namespace safarium
