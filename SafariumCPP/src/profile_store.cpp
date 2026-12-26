#include "profile_store.hpp"
#include "browser_settings.hpp"
#include "json_lite.hpp"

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
    while (!out.empty() && out.back() == '-') out.pop_back();
    if (out.size() > 40) out.resize(40);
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
    std::error_code ec;
    fs::create_directories(fs::path(filePath_).parent_path(), ec);
    return Json::saveFile(filePath_, root, 2);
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

std::string ProfileStore::startUsingProfiles() {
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
    ++revision_;
    save();
    return kPersonalId;
}

std::string ProfileStore::generateUniqueId(const std::string& name) const {
    std::string base = sanitizeId(name);
    if (base.empty() || base == kPersonalId) base = "profile";
    if (!find(base)) return base;
    for (int i = 2; i < 1000; ++i) {
        std::string cand = base + "-" + std::to_string(i);
        if (!find(cand)) return cand;
    }
    std::random_device rd;
    return base + "-" + std::to_string(rd());
}

std::string ProfileStore::createProfile(const std::string& name,
                                        const std::string& symbol,
                                        uint32_t colorHex,
                                        const std::string& favoritesFolder) {
    if (!enabled_) startUsingProfiles();
    std::string cleanName = trimProfileText(name);
    if (cleanName.empty()) cleanName = "Profile " + std::to_string(profiles_.size() + 1);
    if (cleanName.size() > 48) cleanName.resize(48);

    BrowserProfileConfig p;
    p.id = generateUniqueId(cleanName);
    p.name = std::move(cleanName);
    p.symbol = symbol;
    p.colorHex = colorHex ? colorHex : 0xAF52DE;
    p.favoritesFolder = trimProfileText(favoritesFolder);

    std::error_code ec;
    fs::create_directories(dataDirectoryFor(p.id), ec);

    const std::string createdId = p.id;
    profiles_.push_back(std::move(p));
    ++revision_;
    save();
    return createdId;
}

bool ProfileStore::updateProfile(const BrowserProfileConfig& updated) {
    for (auto& p : profiles_) {
        if (p.id != updated.id) continue;
        std::string cleanName = trimProfileText(updated.name);
        if (cleanName.empty()) return false;
        if (cleanName.size() > 48) cleanName.resize(48);
        p.name = std::move(cleanName);
        p.symbol = updated.symbol;
        p.colorHex = updated.colorHex;
        p.favoritesFolder = trimProfileText(updated.favoritesFolder);
        p.newWindowOpensWith = std::clamp(updated.newWindowOpensWith, 0, 3);
        p.newTabOpensWith = std::clamp(updated.newTabOpensWith, 0, 3);
        p.disabledExtensions = updated.disabledExtensions;
        ++revision_;
        save();
        return true;
    }
    return false;
}

bool ProfileStore::setExtensionEnabled(const std::string& profileId, const std::string& extensionId, bool enabled) {
    for (auto& p : profiles_) {
        if (p.id != profileId) continue;
        if (enabled) p.disabledExtensions.erase(extensionId);
        else p.disabledExtensions.insert(extensionId);
        ++revision_;
        save();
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
    if (id == kPersonalId) return false;
    auto it = std::find_if(profiles_.begin(), profiles_.end(), [&](const auto& p) { return p.id == id; });
    if (it == profiles_.end()) return false;

    const std::string dir = dataDirectoryFor(id);
    profiles_.erase(it);
    if (profiles_.size() <= 1) {
        profiles_.clear();
        enabled_ = false;
        defaultProfileId_ = kPersonalId;
    } else if (defaultProfileId_ == id) {
        defaultProfileId_ = profiles_.front().id;
    }
    std::error_code ec;
    if (!dir.empty() && dir != baseDir_) fs::remove_all(dir, ec);
    ++revision_;
    save();
    return true;
}

bool ProfileStore::disableProfiles() {
    enabled_ = false;
    ++revision_;
    return save();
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
