#pragma once

#include "browsing_stores.hpp"
#include "extension_compatibility.hpp"
#include <filesystem>
#include <vector>

namespace safarium {

// Reads only the explicitly selected export file. Supports Netscape HTML and
// Chromium Bookmarks JSON, including nested Reading List folders.
std::vector<BookmarkRecord> readImportedBookmarks(const std::filesystem::path& file);

struct BrowserImportProfile {
    std::string browser, name;
    std::filesystem::path directory;
    bool requiresPermissionGrant = false;
};
struct ImportedExtensionCandidate {
    std::string id, name, version, storeID;
    std::filesystem::path localDirectory, iconPath;
    bool hasManifestKey = false, isAlreadyInstalled = false;
    int manifestVersion = 3;
    ExtensionCompatibility compatibility;
    bool fromSafariBundle = false;
    bool manualInstall = false;
    std::string packagePrefix = "unpacked-";
    std::filesystem::path replaceDirectory;
};
struct BrowserImportScan {
    std::vector<BookmarkRecord> bookmarks;
    std::vector<HistoryEntry> history;
    std::vector<ImportedExtensionCandidate> extensions;
    std::string error;
    bool accessBlocked = false;
};

// Discover profile directories without opening browsing data. The selected
// profile is scanned only after the user chooses it.
std::vector<BrowserImportProfile> discoverImportProfiles();
#ifdef __APPLE__
std::vector<ImportedExtensionCandidate> scanSafariWebExtensions(
    const std::vector<std::filesystem::path>& applicationRoots, const std::vector<InstalledExtension>& installed);
#endif
BrowserImportScan scanImportProfile(const std::filesystem::path& directory,
    const std::vector<InstalledExtension>& installed = {});

} // namespace safarium
