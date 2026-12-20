#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace safarium {

struct ExtensionCompatibility {
    enum class Kind { NativeMV3, Convertible, Incompatible };
    Kind kind = Kind::NativeMV3;
    std::vector<std::string> reasons;
    bool isImportable() const { return kind != Kind::Incompatible; }
    std::string shortBadgeText() const;
    std::string detailTooltip() const;
};

class ExtensionCompatibilityConverter {
public:
    static ExtensionCompatibility analyze(const std::filesystem::path& directory, bool fromSafariBundle);
    static std::filesystem::path convertToChromiumMV3(const std::filesystem::path& source,
        const std::string& extensionID, const std::filesystem::path& stagingRoot);
    static bool isHostPattern(const std::string& permission);
    static std::string sanitizeMV3CSP(std::string raw);
};

} // namespace safarium
