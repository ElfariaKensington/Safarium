#pragma once

#include "json_lite.hpp"
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace safarium {

struct DescribedExtension {
    static constexpr const char* allWebsitesToken = "*";
    static constexpr size_t maxFileCount = 24;
    static constexpr size_t maxTotalBytes = 512000;
    using Files = std::map<std::string, std::string>;

    std::string name, summary;
    std::vector<std::string> sites;
    Files files;

    static std::optional<std::string> host(const std::string& url);
    static bool isValidHost(const std::string& host);
    static bool isValidSite(const std::string& site);
    static std::string displayLabel(const std::string& site);
    static bool isValidRelativePath(const std::string& path);
    std::optional<std::string> validationError() const;
    bool validate(std::string* error = nullptr) const;
    Json toJson() const;
    static std::optional<DescribedExtension> fromJson(const Json&, std::string* error = nullptr);
    static std::optional<DescribedExtension> parse(const std::string& response,
        std::optional<std::string> defaultHost = std::nullopt, std::string* error = nullptr);
    bool operator==(const DescribedExtension&) const = default;
};

struct DescribedExtensionDraft {
    static constexpr const char* metadataFilename = "safarium-described-extension.json";
    static constexpr size_t maxMetadataBytes = DescribedExtension::maxTotalBytes + 65536;

    std::string id;
    int revision = 1;
    DescribedExtension plan;
    std::set<std::string> allowedSites;

    DescribedExtensionDraft() = default;
    explicit DescribedExtensionDraft(DescribedExtension plan, const DescribedExtensionDraft* prior = nullptr);
    static std::vector<std::string> matchPatterns(const std::set<std::string>& allowedSites);
    std::optional<std::string> validationError() const;
    bool validate(std::string* error = nullptr) const;
    Json toJson() const;
    static std::optional<DescribedExtensionDraft> fromJson(const Json&, std::string* error = nullptr);
    static std::optional<DescribedExtensionDraft> parse(const std::string& metadata, std::string* error = nullptr);
    // Pure in-memory representation. This does not write or load an extension.
    std::optional<DescribedExtension::Files> packageFiles(std::string* error = nullptr) const;
    bool operator==(const DescribedExtensionDraft&) const = default;
};

} // namespace safarium
