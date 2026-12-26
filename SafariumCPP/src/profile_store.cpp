#include "profile_store.hpp"
#include "browser_settings.hpp"
#include "site_storage.hpp"
#include "store_json.hpp"
#include "utf8.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <random>

namespace safarium {
namespace fs = std::filesystem;

namespace {
std::string trimProfileText(const std::string& raw) {
    size_t a = 0, b = raw.size();
    while (a < b && std::isspace(static_cast<unsigned char>(raw[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(raw[b - 1]))) --b;
    return raw.substr(a, b - a);
}
} // namespace

const std::vector<ProfilePaletteEntry>& ProfileStore::colorPalette() {
    // Exact 4x4 macOS 27 Safari Profile color palette (row-major; 0 = default neutral).
    static const std::vector<ProfilePaletteEntry> palette = {
        {"Default",    0x000000},
        {"Sky",        0x4BC5EA},
        {"Orchid",     0xC655F5},
        {"Peach",      0xF59D6B},
        {"Slate",      0x95B0B6},
        {"Mauve",      0xB39FB0},
        {"Periwinkle", 0x76A4FA},
        {"Rose",       0xEC6C9B},
        {"Ochre",      0xD8BA59},
        {"Sage",       0xA3BA9E},
        {"Taupe",      0xAE9F96},
        {"Lavender",   0xAA89F5},
        {"Coral",      0xF78578},
        {"Olive",      0xBCC26E},
        {"Mint",       0x99CA7F},
        {"Graphite",   0x7E7E80},
    };
    return palette;
}

const std::vector<ProfileSymbolEntry>& ProfileStore::symbolPalette() {
    // First 5 are the Safari 27 quick-row symbols; remaining 42 match the Safari 27 "..." popover grid (6x7).
    static const std::vector<ProfileSymbolEntry> symbols = {
        // Quick 5 row
        {"Badge",       "sf:person.crop.artframe"},
        {"School",      "sf:graduationcap.fill"},
        {"Work",        "sf:briefcase.fill"},
        {"Build",       "sf:hammer.fill"},
        {"Office",      "sf:building.2.fill"},
        // 6x7 Popover Grid (42 Safari symbols)
        {"Face",        "sf:face.smiling"},
        {"Books",       "sf:books.vertical.fill"},
        {"Rocket",      "sf:paperplane.fill"},
        {"Gift",        "sf:gift.fill"},
        {"Document",    "sf:doc.fill"},
        {"Book",        "sf:book.closed.fill"},
        {"Card",        "sf:creditcard.fill"},
        {"Dining",      "sf:fork.knife"},
        {"Pills",       "sf:pills.fill"},
        {"Health",      "sf:stethoscope"},
        {"Home",        "sf:house.fill"},
        {"Finance",     "sf:building.columns.fill"},
        {"Display",     "sf:tv.fill"},
        {"Audio",       "sf:headphones"},
        {"Nature",      "sf:leaf.fill"},
        {"Figure",      "sf:figure.stand"},
        {"Pets",        "sf:pawprint.fill"},
        {"Shopping",    "sf:cart.fill"},
        {"Shipping",    "sf:shippingbox.fill"},
        {"Transit",     "sf:tram.fill"},
        {"Winter",      "sf:snowflake"},
        {"Flame",       "sf:flame.fill"},
        {"Tools",       "sf:wrench.and.screwdriver.fill"},
        {"Craft",       "sf:scissors"},
        {"Code",        "sf:curlybraces"},
        {"Idea",        "sf:lightbulb.fill"},
        {"Spark",       "sf:asterisk"},
        {"Square",      "sf:square.fill"},
        {"Triangle",    "sf:triangle.fill"},
        {"Diamond",     "sf:diamond.fill"},
        {"Heart",       "sf:heart.fill"},
        {"Star",        "sf:star.fill"},
        {"Music",       "sf:guitars.fill"},
        {"Art",         "sf:paintpalette.fill"},
        {"Globe",       "sf:globe"},
        {"Design",      "sf:pencil"},
        {"Bike",        "sf:bicycle"},
        {"Sunrise",     "sf:sunrise.fill"},
        {"Sunset",      "sf:sunset.fill"},
        {"Camera",      "sf:camera.macro"},
        {"Travel",      "sf:airplane"},
        {"Person",      "sf:person.fill"},
    };
    return symbols;
}

std::string ProfileStore::sanitizeId(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (std::isalnum(ch)) out.push_back(char(std::tolower(ch)));
        else if ((ch == '-' || ch == '_' || ch == ' ') && !out.empty() && out.back() != '-') out.push_back('-');
    }
    // A stored ID can include the disambiguating suffix after its 40-byte stem.
    if (out.size() > 51) out.resize(51);
    while (!out.empty() && out.back() == '-') out.pop_back();
    return out;
}

ProfileStore::ProfileStore(const std::string& storageDir) {
    baseDir_ = storageDir.empty() ? BrowserSettingsStore::appSupportDir() : storageDir;
    filePath_ = baseDir_ + "/profiles.json";
    load();
}

bool ProfileStore::load() {
    ++revision_;
    enabled_ = false;
    defaultProfileId_ = kPersonalId;
    profiles_.clear();
    pendingDeletions_.clear();

    Json root;
    if (!Json::loadFile(filePath_, root) || !root.isObject()) return false;

    enabled_ = root.get("enabled").asBool(false);
    defaultProfileId_ = root.get("defaultProfileId").asString(kPersonalId);
    const auto& arr = root.get("profiles");
    if (arr.isArray()) {
        std::set<std::string> seen;
        for (const auto& item : arr.aval) {
            if (!item.isObject()) continue;
            BrowserProfileConfig p;
            p.id = sanitizeId(item.get("id").asString());
            p.name = trimProfileText(item.get("name").asString());
            if (p.id.empty() || p.name.empty() || !seen.insert(p.id).second) continue;
            const auto& symVal = item.get("symbol");
            p.symbol = symVal.isString() ? symVal.sval : "sf:person.fill";
            p.colorHex = static_cast<uint32_t>(item.get("colorHex").asDouble(0x007AFF));
            p.favoritesFolder = trimProfileText(item.get("favoritesFolder").asString());
            p.newWindowOpensWith = std::clamp(item.get("newWindowOpensWith").asInt(0), 0, 3);
            p.newTabOpensWith = std::clamp(item.get("newTabOpensWith").asInt(0), 0, 3);
            const auto& disabled = item.get("disabledExtensions");
            if (disabled.isArray()) {
                for (const auto& ext : disabled.aval) {
                    if (ext.isString() && !ext.sval.empty()) p.disabledExtensions.insert(ext.sval);
                }
            }
            profiles_.push_back(std::move(p));
        }
    }
    const auto& removed = root.get("pendingDeletions");
    if (removed.isArray()) {
        for (const auto& item : removed.aval) {
            if (item.isString() && !item.sval.empty() && item.sval != kPersonalId &&
                sanitizeId(item.sval) == item.sval && !find(item.sval))
                pendingDeletions_.insert(item.sval);
        }
    }
    if (profiles_.empty()) {
        enabled_ = false;
        defaultProfileId_ = kPersonalId;
    } else if (!find(defaultProfileId_)) {
        defaultProfileId_ = profiles_.front().id;
    }
    return true;
}

bool ProfileStore::save() const {
    Json root = Json::object();
    root["enabled"] = Json(enabled_);
    root["defaultProfileId"] = Json(defaultProfileId_);
    Json arr = Json::array();
    for (const auto& p : profiles_) {
        Json obj = Json::object();
        obj["id"] = Json(p.id);
        obj["name"] = Json(p.name);
        obj["symbol"] = Json(p.symbol);
        obj["colorHex"] = Json(double(p.colorHex));
        obj["favoritesFolder"] = Json(p.favoritesFolder);
        obj["newWindowOpensWith"] = Json(p.newWindowOpensWith);
        obj["newTabOpensWith"] = Json(p.newTabOpensWith);
        Json dis = Json::array();
        for (const auto& ext : p.disabledExtensions) dis.push(Json(ext));
        obj["disabledExtensions"] = std::move(dis);
        arr.push(std::move(obj));
    }
    root["profiles"] = std::move(arr);
    if (!pendingDeletions_.empty()) {
        Json removed = Json::array();
        for (const auto& id : pendingDeletions_) removed.push(Json(id));
        root["pendingDeletions"] = std::move(removed);
    }
    std::error_code ec;
    fs::create_directories(fs::path(filePath_).parent_path(), ec);
    return saveStoreJson(filePath_, root);
}

const BrowserProfileConfig* ProfileStore::find(const std::string& id) const {
    for (const auto& p : profiles_) {
        if (p.id == id) return &p;
    }
    return nullptr;
}

const BrowserProfileConfig* ProfileStore::activeOrDefault(const std::string& id) const {
    if (auto* p = find(id)) return p;
    if (auto* p = find(defaultProfileId_)) return p;
    return profiles_.empty() ? nullptr : &profiles_.front();
}

void ProfileStore::ensurePersonal() {
    enabled_ = true;
    if (!find(kPersonalId)) {
        BrowserProfileConfig personal;
        personal.id = kPersonalId;
        personal.name = "Personal";
        personal.symbol = "sf:person.fill";
        personal.colorHex = 0;
        profiles_.insert(profiles_.begin(), std::move(personal));
    }
    defaultProfileId_ = kPersonalId;
}

bool ProfileStore::saveProfileList(ProfileStore&& next) {
    if (!next.save()) return false;
    profiles_ = std::move(next.profiles_);
    pendingDeletions_ = std::move(next.pendingDeletions_);
    enabled_ = next.enabled_;
    defaultProfileId_ = std::move(next.defaultProfileId_);
    ++revision_;
    return true;
}

std::string ProfileStore::startUsingProfiles() {
    auto next = *this;
    next.ensurePersonal();
    return saveProfileList(std::move(next)) ? kPersonalId : "";
}

std::string ProfileStore::generateUniqueId(const std::string& name) const {
    std::string base = sanitizeId(name);
    if (base.size() > 40) base.resize(40);
    if (!base.empty() && base.back() == '-') base.pop_back();
    if (base.empty() || base == kPersonalId) base = "profile";
    // Chromium can keep the old storage partition alive until shutdown,
    // even when the last tab closed and its on-disk files disappeared.
    auto available = [&](const std::string& id) {
        if (find(id) || pendingDeletions_.contains(id)) return false;
        std::error_code ec;
        return !fs::exists(dataDirectoryFor(id), ec) && !ec &&
               !fs::exists(fs::path(baseDir_) / "ProfileCPP" / cacheName(id), ec) && !ec;
    };
    if (available(base)) return base;
    for (int i = 2; i < 1000; ++i) {
        std::string cand = base + "-" + std::to_string(i);
        if (available(cand)) return cand;
    }
    std::random_device rd;
    const auto candidate = base + "-" + std::to_string(rd());
    return available(candidate) ? candidate : "";
}

std::string ProfileStore::createProfile(const std::string& name,
                                        const std::string& symbol,
                                        uint32_t colorHex,
                                        const std::string& favoritesFolder) {
    auto next = *this;
    if (!next.enabled_) next.ensurePersonal();
    std::string cleanName = trimProfileText(name);
    if (cleanName.empty()) cleanName = "Profile " + std::to_string(next.profiles_.size() + 1);
    truncateUtf8(cleanName, 48);

    BrowserProfileConfig p;
    p.id = next.generateUniqueId(cleanName);
    if (p.id.empty()) return {};
    p.name = std::move(cleanName);
    p.symbol = symbol;
    p.colorHex = colorHex ? colorHex : 0xAF52DE;
    p.favoritesFolder = trimProfileText(favoritesFolder);

    std::error_code ec;
    const auto directory = dataDirectoryFor(p.id);
    const bool created = fs::create_directories(directory, ec);
    if (ec) return {};
    const std::string createdId = p.id;
    next.profiles_.push_back(std::move(p));
    if (!saveProfileList(std::move(next))) {
        if (created) fs::remove(directory, ec);
        return {};
    }
    return createdId;
}

bool ProfileStore::updateProfile(const BrowserProfileConfig& updated) {
    for (auto& p : profiles_) {
        if (p.id != updated.id) continue;
        std::string cleanName = trimProfileText(updated.name);
        if (cleanName.empty()) return false;
        truncateUtf8(cleanName, 48);
        const auto original = p;
        p.name = std::move(cleanName);
        p.symbol = updated.symbol;
        p.colorHex = updated.colorHex;
        p.favoritesFolder = trimProfileText(updated.favoritesFolder);
        p.newWindowOpensWith = std::clamp(updated.newWindowOpensWith, 0, 3);
        p.newTabOpensWith = std::clamp(updated.newTabOpensWith, 0, 3);
        p.disabledExtensions = updated.disabledExtensions;
        if (!save()) {
            p = original;
            return false;
        }
        ++revision_;
        return true;
    }
    return false;
}

bool ProfileStore::setExtensionEnabled(const std::string& profileId, const std::string& extensionId, bool enabled) {
    for (auto& p : profiles_) {
        if (p.id != profileId) continue;
        const auto original = p.disabledExtensions;
        if (enabled) p.disabledExtensions.erase(extensionId);
        else p.disabledExtensions.insert(extensionId);
        if (!save()) {
            p.disabledExtensions = original;
            return false;
        }
        ++revision_;
        return true;
    }
    return false;
}

bool ProfileStore::isExtensionEnabled(const std::string& profileId, const std::string& extensionId) const {
    if (!isEnabled()) return true;
    const auto* p = activeOrDefault(profileId);
    if (!p) return true;
    return p->disabledExtensions.find(extensionId) == p->disabledExtensions.end();
}

bool ProfileStore::deleteProfile(const std::string& id) {
    if (id == kPersonalId || !find(id)) return false;
    const auto directory = fs::path("Profiles") / id;
    auto next = *this;
    std::erase_if(next.profiles_, [&](const auto& p) { return p.id == id; });
    next.pendingDeletions_.insert(id);
    if (next.profiles_.size() <= 1) {
        next.enabled_ = false;
        next.defaultProfileId_ = kPersonalId;
    } else if (next.defaultProfileId_ == id) {
        next.defaultProfileId_ = next.profiles_.front().id;
    }
    // Never remove a profile's files while the on-disk list still references it.
    if (!saveProfileList(std::move(next))) return false;
    // Check the parent directory too, just as on a retry after shutdown.
    site_storage::removeTree(baseDir_, directory);
    return true;
}

bool ProfileStore::finishPendingDeletions() {
    if (pendingDeletions_.empty()) return true;
    auto next = *this;
    for (const auto& id : pendingDeletions_) {
        if (site_storage::removeTree(baseDir_, fs::path("ProfileCPP") / cacheName(id)) &&
            site_storage::removeTree(baseDir_, fs::path("Profiles") / id))
            next.pendingDeletions_.erase(id);
    }
    if (next.pendingDeletions_.size() != pendingDeletions_.size() && !saveProfileList(std::move(next)))
        return false;
    return pendingDeletions_.empty();
}

bool ProfileStore::disableProfiles() {
    auto next = *this;
    next.enabled_ = false;
    return saveProfileList(std::move(next));
}

std::string ProfileStore::dataDirectoryFor(const std::string& id) const {
    const std::string clean = sanitizeId(id);
    if (clean.empty() || clean == kPersonalId) return baseDir_;
    return baseDir_ + "/Profiles/" + clean;
}

std::string ProfileStore::sessionPathFor(const std::string& id) const {
    return dataDirectoryFor(id) + "/session-cpp.json";
}

} // namespace safarium
