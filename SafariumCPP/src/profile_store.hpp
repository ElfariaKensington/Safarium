#pragma once
#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace safarium {

struct BrowserProfileConfig {
    std::string id;
    std::string name;
    std::string symbol = "sf:person.fill";
    uint32_t colorHex = 0x007AFF;
    std::string favoritesFolder; // empty = default Favorites
    int newWindowOpensWith = 0;  // 0=Start Page, 1=Homepage, 2=Empty Page, 3=Same Page
    int newTabOpensWith = 0;     // 0=Start Page, 1=Homepage, 2=Empty Page, 3=Same Page
    std::set<std::string> disabledExtensions;

    bool isPersonal() const { return id == "personal"; }
};

struct ProfilePaletteEntry {
    const char* name;
    uint32_t hex;
};

struct ProfileSymbolEntry {
    const char* label;
    const char* symbol;
};

// Cross-platform Safari 27-compatible Profiles store persisted in <appSupportDir>/profiles.json.
// "personal" always maps directly to <appSupportDir> so enabling Profiles preserves existing user data.
// Secondary browser stores live under <appSupportDir>/Profiles/<id>.
// CEF manages a separate cache directly under its root for each profile.
class ProfileStore {
public:
    static constexpr const char* kPersonalId = "personal";

    static const std::vector<ProfilePaletteEntry>& colorPalette();
    static const std::vector<ProfileSymbolEntry>& symbolPalette();
    static std::string sanitizeId(const std::string& raw);
    static std::string cacheName(const std::string& id) { return "Safarium-" + id; }

    explicit ProfileStore(const std::string& storageDir = "");

    bool load();
    bool save() const;

    bool isEnabled() const { return enabled_; }
    const std::vector<BrowserProfileConfig>& profiles() const { return profiles_; }
    const std::string& defaultProfileId() const { return defaultProfileId_; }
    uint64_t revision() const { return revision_; }

    const BrowserProfileConfig* find(const std::string& id) const;
    const BrowserProfileConfig* activeOrDefault(const std::string& id) const;

    // Enables Profiles and creates the Personal profile from current browser settings if absent.
    // Returns the Personal profile ID, or an empty string on save failure.
    std::string startUsingProfiles();

    // Creates a secondary profile and returns its ID, or an empty string on failure.
    std::string createProfile(const std::string& name,
                              const std::string& symbol = "sf:briefcase.fill",
                              uint32_t colorHex = 0xAF52DE,
                              const std::string& favoritesFolder = "");

    bool updateProfile(const BrowserProfileConfig& updated);
    bool setExtensionEnabled(const std::string& profileId, const std::string& extensionId, bool enabled);
    bool isExtensionEnabled(const std::string& profileId, const std::string& extensionId) const;

    // Only secondary profiles can be removed. Keep Personal when the last one is deleted.
    bool deleteProfile(const std::string& id);
    // Only run before opening secondary CEF contexts or after CefShutdown.
    bool finishPendingDeletions();

    // Resets Profiles back to disabled state when only Personal remains or when requested.
    bool disableProfiles();

    // Isolated data directory for a profile ("personal" -> baseDir_; others -> baseDir_/Profiles/<id>).
    std::string dataDirectoryFor(const std::string& id) const;
    std::string sessionPathFor(const std::string& id) const;

private:
    std::string baseDir_;
    std::string filePath_;
    bool enabled_ = false;
    std::string defaultProfileId_ = kPersonalId;
    std::vector<BrowserProfileConfig> profiles_;
    std::set<std::string> pendingDeletions_;
    uint64_t revision_ = 0;

    void ensurePersonal();
    bool saveProfileList(ProfileStore&& next);
    std::string generateUniqueId(const std::string& name) const;
};

} // namespace safarium
