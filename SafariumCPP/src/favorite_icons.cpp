#include "safarium_app.hpp"
#include "json_lite.hpp"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>

namespace safarium {
namespace {
namespace fs = std::filesystem;

fs::path iconDir(const char* folder) {
    return fs::path(BrowserSettingsStore::iconCacheDir()) / folder;
}

bool readArtwork(const Json& meta, TouchArtwork& art) {
    if (meta.get("version").asInt() != 3 || !meta.get("hasTouchIcon").isBool() ||
        !meta.get("isOpaque").isBool() || !meta.get("hasTightEdges").isBool()) return false;
    art.opaque = meta.get("isOpaque").asBool();
    art.tight = meta.get("hasTightEdges").asBool();
    if (meta.get("r").isNumber() && meta.get("g").isNumber() && meta.get("b").isNumber()) {
        auto channel = [&](const char* key) {
            return uint32_t(std::round(std::clamp(meta.get(key).asDouble(), 0., 1.) * 255));
        };
        art.accent = (channel("r") << 16) | (channel("g") << 8) | channel("b");
    }
    return true;
}

bool loadArtwork(const fs::path& directory, const std::string& domain, TouchArtwork& artwork, lg::Image& image) {
    Json meta;
    TouchArtwork candidate;
    if (!Json::loadFile((directory / (domain + ".meta.json")).string(), meta) ||
        !readArtwork(meta, candidate)) return false;
    lg::Image icon;
    if (meta.get("hasTouchIcon").asBool()) {
        icon = lg::loadImageFile((directory / (domain + ".png")).string());
        if (!icon || !isTouchArtworkSize(icon.width(), icon.height())) return false;
    }
    artwork = candidate;
    image = std::move(icon);
    return true;
}

fs::path bundledArtworkDir() {
    return BrowserSettingsStore::componentsDir() / "FavoriteArtwork";
}

bool saveIcon(const fs::path& dir, const std::string& domain, const std::vector<uint8_t>& bytes) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) return false;
    std::ofstream file(dir / (domain + ".png"), std::ios::binary);
    file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    file.close();
    return bool(file);
}
} // namespace

SiteFavicon SafariumApp::cacheFavicon(const std::string& domain, const std::vector<uint8_t>& png, bool persist) {
    bool darkMark = false;
    auto image = WebEngine::shared().decodeFavicon(png, darkMark);
    if (!image || !isFaviconArtworkSize(image.width(), image.height())) return {};
    auto icon = SiteFavicon::fromImage(image, darkMark);
    if (privateMode_) {
        privateFavicons_[domain] = icon;
    } else {
        profile_->favicons[domain] = icon;
        profile_->sharedMissingImages.erase("ico:" + domain);
        if (persist) saveIcon(iconDir("Favicons"), domain, png);
    }
    return icon;
}

SiteFavicon SafariumApp::domainFavicon(const std::string& domain) {
    if (domain.empty() || domain.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-_") != std::string::npos)
        return {};
    if (privateMode_) {
        if (auto it = privateFavicons_.find(domain); it != privateFavicons_.end()) return it->second;
    }
    if (auto it = profile_->favicons.find(domain); it != profile_->favicons.end()) return it->second;
    const std::string key = "ico:" + domain;
    if (profile_->sharedMissingImages.contains(key)) return {};
    for (const auto& path : {iconDir("Favicons") / (domain + ".png"),
                            fs::path(BrowserSettingsStore::appSupportDir()) / "Cache" / "Favicons" / (domain + ".png")}) {
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const auto length = input.tellg();
        if (length <= 0 || length > 8 * 1024 * 1024) continue;
        std::vector<uint8_t> bytes(static_cast<size_t>(length));
        if (input.seekg(0).read(reinterpret_cast<char*>(bytes.data()), length)) {
            if (auto icon = cacheFavicon(domain, bytes, false)) return icon;
        }
    }
    if (privateMode_) privateFavicons_.try_emplace(domain);
    else profile_->sharedMissingImages.insert(key);
    return {};
}

SiteFavicon SafariumApp::tabFavicon(int index) {
    const auto domain = extractDomain(bar_.tabs[index].address);
    if (index < int(webTabs_.size())) {
        const auto& slot = webTabs_[index];
        if (slot.pageIcon && extractDomain(slot.url) == domain) return slot.pageIcon;
    }
    return domainFavicon(domain);
}

void SafariumApp::requestDomainFavicon(const std::string& url, const std::string& domain) {
    if (privateMode_ || !WebEngine::shared().isAvailable() ||
        (!url.starts_with("http://") && !url.starts_with("https://")) ||
        domain.empty() || domain.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-_") != std::string::npos ||
        domainFavicon(domain) || !requestedFavicons_.insert(domain).second) return;
    touchFetcher_.request(url, [this, domain](std::vector<uint8_t> png, std::string) {
        // A live page can deliver its actual icon while discovery is in flight.
        if (!png.empty() && !profile_->favicons.contains(domain) && cacheFavicon(domain, png, true))
            wakeDisplay();
    }, true);
}

void SafariumApp::requestBookmarkDescription(const std::string& url) {
    if (privateMode_ || !WebEngine::shared().isAvailable() ||
        (!url.starts_with("http://") && !url.starts_with("https://")) ||
        !requestedDescriptions_.insert(url).second) return;
    touchFetcher_.requestDescription(url, [this, url](std::string desc) {
        if (!desc.empty() && bookmarksStore_.updateDescription(url, desc)) {
            savedPagesChanged();
            wakeDisplay();
        }
    });
}

void SafariumApp::requestReadingListPreview(const std::string& url) {
    if (privateMode_ || !WebEngine::shared().isAvailable() ||
        (!url.starts_with("http://") && !url.starts_with("https://")) ||
        !requestedReadingPreviews_.insert(url).second) return;
    touchFetcher_.requestPagePreview(url, [this, url, profile = activeProfileId_](std::vector<uint8_t> png, std::string desc) {
        if (profile != activeProfileId_) return;
        bool changed = false;
        if (!desc.empty() && bookmarksStore_.updateDescription(url, desc)) {
            savedPagesChanged();
            changed = true;
        }
        if (!png.empty()) {
            bool backing = false;
            auto img = WebEngine::shared().decodeFavicon(png, backing);
            if (img) {
                activeThumbnailCache().put(url, img, true);
                changed = true;
            }
        }
        if (changed) wakeDisplay();
    });
}

void SafariumApp::loadFavoriteIcons() {
    touchIconsDirty_ = false;
    auto dir = iconDir("TouchIcons");
    const auto legacy = fs::path(BrowserSettingsStore::appSupportDir()) / "Cache" / "TouchIcons";
    for (const auto& recent : recents_) requestDomainFavicon(recent.url, recent.domain);
    for (const auto& bookmark : bookmarks_) {
        requestDomainFavicon(bookmark.url, bookmark.domain);
        if (bookmark.description.empty() && bookmarkSnippet(bookmark).empty())
            requestBookmarkDescription(bookmark.url);
    }
    for (const auto& rl : readingList_) {
        requestDomainFavicon(rl.summary, rl.domain);
        if (rl.description.empty() || !activeThumbnailCache().get(rl.summary))
            requestReadingListPreview(rl.summary);
    }
    for (const auto& favorite : favorites_) {
        const auto& host = favorite.domain;
        requestDomainFavicon(favorite.url, host);
        if ((!favorite.url.starts_with("http://") && !favorite.url.starts_with("https://")) ||
            host.empty() || host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-_") != std::string::npos ||
            touchArtwork_.contains(host) || requestedTouchIcons_.contains(host)) continue;
        auto storeArtwork = [&](const TouchArtwork& art, const lg::Image& icon) {
            touchArtwork_[host] = art;
            profile_->sharedTouchArtwork[host] = art;
            if (icon) {
                images_["touch:" + host] = icon;
                profile_->sharedImages["touch:" + host] = icon;
            } else {
                images_.erase("touch:" + host);
                profile_->sharedImages.erase("touch:" + host);
            }
        };
        TouchArtwork bundled;
        lg::Image bundledIcon;
        // The default Favorites use the same artwork in both desktop shells.
        // A previously fetched favicon or failed cache entry must not mask it.
        if (loadArtwork(bundledArtworkDir(), host, bundled, bundledIcon)) {
            storeArtwork(bundled, bundledIcon);
            continue;
        }
        if (auto artIt = profile_->sharedTouchArtwork.find(host); artIt != profile_->sharedTouchArtwork.end()) {
            touchArtwork_[host] = artIt->second;
            if (auto imgIt = profile_->sharedImages.find("touch:" + host); imgIt != profile_->sharedImages.end()) {
                images_["touch:" + host] = imgIt->second;
            }
            continue;
        }
        if (!profile_->sharedMissingTouchArtwork.contains(host)) {
            TouchArtwork art;
            lg::Image icon;
            if (loadArtwork(dir, host, art, icon) || loadArtwork(legacy, host, art, icon)) {
                storeArtwork(art, icon);
                continue;
            }
            profile_->sharedMissingTouchArtwork.insert(host);
        }
        if (privateMode_ || !WebEngine::shared().isAvailable()) continue;
        requestedTouchIcons_.insert(host);
        touchFetcher_.request(favorite.url, [this, host](std::vector<uint8_t> png, std::string theme) {
            requestedTouchIcons_.erase(host);
            if (!images_.contains("touch:" + host)) acceptFavoriteIcon(host, png, theme, false);
            wakeDisplay();
        });
    }
}

void SafariumApp::acceptFavoriteIcon(const std::string& domain, const std::vector<uint8_t>& png,
                                     const std::string& theme, bool fromTab) {
    TouchArtwork bundled;
    lg::Image bundledIcon;
    if (loadArtwork(bundledArtworkDir(), domain, bundled, bundledIcon)) return;
    TouchArtwork art;
    bool needsLightBacking = false;
    auto icon = png.empty() ? lg::Image{} : WebEngine::shared().decodeFavicon(png, needsLightBacking, &art);
    const bool large = icon && isTouchArtworkSize(icon.width(), icon.height());
    if (large) {
        images_["touch:" + domain] = icon;
        profile_->sharedImages["touch:" + domain] = icon;
        art.accent.reset();
    } else {
        if (fromTab) return;
        if (!art.accent) art.accent = touchThemeColor(theme);
        art.opaque = true;
        art.tight = false;
    }
    // A failed network request should be retryable on a later launch.
    if (!icon && !art.accent) {
        requestedTouchIcons_.insert(domain);
        return;
    }
    touchArtwork_[domain] = art;
    profile_->sharedTouchArtwork[domain] = art;
    profile_->sharedMissingTouchArtwork.erase(domain);
    if (privateMode_) return;
    auto dir = iconDir("TouchIcons");
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec || (large && !saveIcon(dir, domain, png))) return;
    Json meta = Json::object();
    meta["version"] = 3;
    meta["isOpaque"] = art.opaque;
    meta["hasTightEdges"] = art.tight;
    meta["hasTouchIcon"] = large;
    if (art.accent) {
        meta["r"] = ((*art.accent >> 16) & 255) / 255.;
        meta["g"] = ((*art.accent >> 8) & 255) / 255.;
        meta["b"] = (*art.accent & 255) / 255.;
    }
    Json::saveFile((dir / (domain + ".meta.json")).string(), meta, 0);
}
} // namespace safarium
