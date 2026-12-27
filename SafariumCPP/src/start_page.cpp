#include "safarium_app.hpp"
#include "welcome.hpp"
#include <algorithm>
#include <cmath>

namespace safarium {
using namespace lg;

void drawFavoriteBadge(const ElementContext& ctx, DrawList& out, FavoritePose pose,
                       Rect icon, bool dark, bool popover, Vec4 clip, float opacity) {
    const float a = opacity * pose.opacity;
    if (a <= 0) return;
    const auto badge = pose.badge(icon);
    const auto fill = dark ? Vec4::rgba(.94f, .94f, .96f, a * (popover ? .95f : .96f))
                           : Vec4::rgba(.2f, .2f, .22f, .90f * a);
    const auto edge = dark ? Vec4::rgba(0, 0, 0, .18f * a) : Vec4::rgba(1, 1, 1, .22f * a);
    out.uiOverlayRects.push_back(makeRectCmd(ctx, badge, 10, fill, edge, .5f, {}, 0, 0, clip));
    putTextCmd(ctx, out, "sf:xmark", badge.center().x, badge.center().y, 9, FontWeight::Bold,
               dark ? Vec4::rgba(.14f, .14f, .16f, .95f * a) : Vec4::rgba(1, 1, 1, .96f * a), 1, 2, clip);
    out.texts.back().snapToPixels = false;
}

// Image commands are axis aligned. Sample the original premultiplied artwork
// and its rounded backing together so both edges rotate around the same pivot.
bool drawTiltedFavorite(DrawList& out, const Image& image, Rect icon, Rect artwork, float radius,
                        float angle, Vec4 background, ImageStyle style) {
    if (image.hasNativeSurface() || icon.w <= 0) return false;
    const auto src = image.pixels();
    const int w = image.width(), h = image.height();
    if (image && src.size() < size_t(w) * h * 4) return false;
    // Two samples per point plus two points of transparent padding on each edge.
    const int side = int(std::ceil(icon.w * 2)) + 8;
    const float mid = side * .5f - .5f, half = icon.w * .5f;
    const float c = std::cos(angle) * .5f, s = std::sin(angle) * .5f;
    const float scale = (style.scale == ImageScale::Fit ? std::max(w, h) : std::min(w, h)) / artwork.w;
    const float bg[] = {255 * background.x, 255 * background.y, 255 * background.z, 255};
    std::vector<uint8_t> pixels(side * side * 4);
    for (int y = 0; y < side; ++y) {
        for (int x = 0; x < side; ++x) {
            const float u = c * (x - mid) + s * (y - mid);
            const float v = c * (y - mid) - s * (x - mid);
            const float dx = std::max(0.f, std::abs(u) - half + radius);
            const float dy = std::max(0.f, std::abs(v) - half + radius);
            const float coverage = clampf(.5f + 2.f * (radius - std::sqrt(dx * dx + dy * dy)), 0, 1);
            if (!coverage) continue;
            auto dst = pixels.data() + 4 * (y * side + x);
            const float ax = u * scale + w * .5f, ay = v * scale + h * .5f;
            if (!image || (style.scale == ImageScale::Fit && (ax < 0 || ay < 0 || ax >= w || ay >= h))) {
                for (int k = 0; k < 4; ++k) dst[k] = uint8_t(coverage * bg[k] + .5f);
                continue;
            }
            const float sx = clampf(ax - .5f, 0, float(w - 1)), sy = clampf(ay - .5f, 0, float(h - 1));
            const int x0 = int(sx), y0 = int(sy);
            const int step = x0 + 1 < w ? 4 : 0;
            const auto top = src.data() + 4 * (y0 * w + x0);
            const auto bottom = y0 + 1 < h ? top + w * 4 : top;
            const auto sample = [&](int k) {
                return lerpf(lerpf(top[k], top[k + step], sx - x0),
                             lerpf(bottom[k], bottom[k + step], sx - x0), sy - y0);
            };
            const float a = sample(3);
            const float backing = background.w > 0 ? 1.f - a / 255.f : 0;
            for (int k = 0; k < 3; ++k)
                dst[k] = uint8_t(coverage * (sample(k) + bg[k] * backing) + .5f);
            dst[3] = uint8_t(coverage * (background.w > 0 ? 255.f : a) + .5f);
        }
    }
    style.scale = ImageScale::Stretch;
    style.radius = 0;
    const Rect frame{icon.center().x - side * .25f, icon.center().y - side * .25f, side * .5f, side * .5f};
    return out.drawImage(Image::fromPixels(side, side, pixels, PixelFormat::PremultipliedRGBA8), frame, style);
}

std::array<SafariumApp::StartSection, SafariumApp::startSectionCount> SafariumApp::startSections() const {
    using Pref = BrowserSettingsData;
    // Indexed by identity, so the checkmark and motion stay with the same row while dragging.
    std::array<StartSection, startSectionCount> rows{{
        {"Favorites", "sf:star", &Pref::showFavoritesInStartPage, true},
        {"Recently Viewed", "sf:rectangle.stack", &Pref::showRecentlyViewed, !privateMode_ || !recents_.empty()},
        {"Suggestions", "sf:globe", &Pref::showSuggestionsInStartPage, !privateMode_},
        {"Privacy Report", "sf:shield.lefthalf.filled", &Pref::showPrivacyReportInStartPage, !privateMode_},
        {"Reading List", "lg:eyeglasses", &Pref::showReadingListInStartPage, !privateMode_},
        {"Recently Closed Tabs", "sf:square.on.square", &Pref::showRecentlyClosedInStartPage, !privateMode_},
        {"Frequently Visited", "sf:clock", &Pref::showFrequentlyVisited, !privateMode_},
        {"Background Image", "sf:photo", &Pref::showBackgroundImage, true}
    }};
    float y = 36.f;
    const auto& order = startReorder_.source >= 0 ? startReorder_.preview : settingsStore_.data().startPageOrder;
    for (auto id : order) {
        if (!rows[id].visible) continue;
        rows[id].y = y;
        y += startRowPitch;
    }
    if (!privateMode_) {
        rows[frequentRow].y = y + 36.f;
        y += 68.f;
    }
    rows[backgroundRow].y = y + 12.f;
    return rows;
}

void SafariumApp::moveStartSection(Vec2 local, Rect box) {
    auto& drag = startReorder_;
    const int source = popoverPressIndex_;
    if (source < 0 || source >= start_page::Count) return;
    if (drag.source < 0 && std::hypot(local.x - drag.down.x, local.y - drag.down.y) < 5.f) return;
    const auto rows = startSections();
    const auto& order = settingsStore_.data().startPageOrder;
    start_page::Order visible{};
    int count = 0, from = -1;
    for (auto id : order) {
        if (!rows[id].visible) continue;
        if (source == id) from = count;
        visible[count++] = id;
    }
    if (from < 0 || count < 2) return;
    drag.source = source;
    const float y = clampf(local.y - box.y - drag.grab, 36.f, 36.f + (count - 1) * startRowPitch);
    startRowY_[source].snap(y);
    const int to = int(std::round((y - 36.f) / startRowPitch));
    if (to > from) std::rotate(visible.begin() + from, visible.begin() + from + 1, visible.begin() + to + 1);
    if (to < from) std::rotate(visible.begin() + to, visible.begin() + from, visible.begin() + from + 1);
    // Private windows only move their visible rows. Keep hidden slots intact.
    drag.preview = order;
    auto next = visible.begin();
    for (auto& id : drag.preview) if (rows[id].visible) id = *next++;
    stepStartRows(0);
}

void SafariumApp::finishStartReorder(bool commit) {
    if (startReorder_.source < 0) return;
    auto& order = settingsStore_.data().startPageOrder;
    if (commit && order != startReorder_.preview) {
        order = startReorder_.preview;
        settingsStore_.save();
        for (auto* window : profile_->browserWindows) if (window) window->wakeDisplay();
    }
    startReorder_ = {};
    popoverPressKind_ = 0;
    popoverPressIndex_ = -1;
    stepStartRows(0);
}

Rect SafariumApp::StartLayout::tile(int index) const {
    const float scale = width / Metrics::kStartColumnW;
    return {x + (index % Metrics::kFavCols) * (Metrics::kFavCellW + Metrics::kFavColGap) * scale,
            favoritesY + 50 + (index / Metrics::kFavCols) * (Metrics::kFavCellH + Metrics::kFavRowGap),
            Metrics::kFavCellW * scale, Metrics::kFavCellH};
}

Rect SafariumApp::StartLayout::card(int index) const {
    const float w = (width - 2 * Metrics::kRecentCardGap) / 3;
    return {x + index * (w + Metrics::kRecentCardGap), recentY + 50, w, Metrics::kRecentCardH};
}

Rect SafariumApp::StartLayout::linkPill(float y, int index) const {
    const float w = (width - 8.0f) * 0.5f;
    return {x + (index % 2) * (w + 8.0f), y + 39.0f + (index / 2) * 48.0f, w, 40.0f};
}

Rect SafariumApp::StartLayout::readingCard(int index) const {
    const int columns = width >= 560.f ? 2 : 1;
    const float w = (width - (columns - 1) * 14.f) / columns;
    return {x + (index % columns) * (w + 14.f), readingY + 38.f + (index / columns) * 118.f, w, 104.f};
}

Rect SafariumApp::StartLayout::clearClosedBtn() const {
    return {x + width - 74.0f, closedY, 74.0f, 24.0f};
}

// Read live tabs on demand so closing, moving or duplicating a tab does
// not depend on a history write. Capture stable slot IDs only on menu open.
int SafariumApp::recentTabs(const RecentVisit& visit, std::vector<RecentVisit::Page>* pages) const {
    int count = 0;
    for (size_t i = 0; i < bar_.tabs.size() && i < webTabs_.size(); ++i) {
        const auto& tab = bar_.tabs[i];
        if (!tab.isWebPage() || BrowserSettingsStore::normalizeHost(tab.address) != visit.domain) continue;
        ++count;
        if (pages) pages->push_back({tab.title, tab.address, webTabs_[i].slotId});
    }
    return count;
}

std::string SafariumApp::recentPillLabel(const RecentVisit& visit) const {
    const int tabs = recentTabs(visit);
    if (tabs) return std::to_string(tabs) + (tabs == 1 ? " Tab" : " Tabs");
    return std::to_string(visit.pages.size()) + (visit.pages.size() == 1 ? " Page" : " Pages");
}

void SafariumApp::openRecentMenu(const RecentVisit& visit, Rect pill) {
    recentPillMenuPages_.clear();
    if (!recentTabs(visit, &recentPillMenuPages_)) recentPillMenuPages_ = visit.pages;
    if (recentPillMenuPages_.empty()) return;
    std::vector<ContextMenu::Item> items;
    for (const auto& page : recentPillMenuPages_) {
        ContextMenu::Item row{page.title.empty() ? page.url : page.title, int(items.size()) + 1};
        if (row.label != page.url) row.subtitle = page.url;
        row.symbol = page.slotId ? "sf:square.on.square" : "sf:clock";
        items.push_back(std::move(row));
    }
    openWebMenu(startMenu_, std::move(items), {pill.x, pill.bottom()}, {vpW_, vpH_},
                darkMode_, rendererRef_, /*atPointer=*/false);
}

Rect SafariumApp::recentPill(Rect card, const std::string& label) const {
    const float w = rendererRef_ ? rendererRef_->measureTextWidth(label, 10.5f, FontWeight::Semibold) : 24.f;
    const float pillW = std::min(card.w - 29.f, w + 26.5f);
    return {card.x + 14.5f, card.bottom() - 34.f, pillW, 22.f};
}

SafariumApp::StartLayout SafariumApp::startLayout(float offsetY) const {
    StartLayout l{};
    const auto pane = contentBounds();
    l.width = std::max(1.f, std::min(Metrics::kStartColumnW, pane.w - 48));
    l.x = pane.x + (pane.w - l.width) * .5f;
    l.top = pageTop() + Metrics::kStartTopPadding - offsetY;
    const auto& prefs = settingsStore_.data();
    float y = l.top + (privateMode_ ? 140 + 24 : 0);
    // Drawing, hit testing and scroll limits share the same section positions,
    // including empty sections and the in-between frames of Favorites expansion.
    for (auto section : prefs.startPageOrder) {
        switch (section) {
        case start_page::Favorites: {
            l.favoritesY = y;
            if (!prefs.showFavoritesInStartPage) break;
            if (favorites_.empty()) {
                y += 132.f;
                break;
            }
            const int expanded = int(favorites_.size());
            const int collapsed = std::min(16, expanded);
            l.count = startShowAll_ || startPress_.dragging ? expanded : collapsed;
            const float progress = startFavoritesExpansion_.initialized ? startFavoritesExpansion_.value : 0;
            y = lerpf(l.tile(collapsed - 1).bottom(), l.tile(expanded - 1).bottom(), progress) + 24;
            break;
        }
        case start_page::RecentlyViewed:
            l.recentY = y;
            l.recent = prefs.showRecentlyViewed && (!privateMode_ || !recents_.empty());
            if (l.recent) y += 50 + (recents_.empty() ? 0 : Metrics::kRecentCardH) + 24;
            break;
        case start_page::Suggestions:
            l.suggestionsY = y;
            if (!privateMode_ && prefs.showSuggestionsInStartPage && prefs.showFrequentlyVisited)
                l.suggestionCount = int(frequentSites_.size());
            if (l.suggestionCount) y = l.suggestionPill(l.suggestionCount - 1).bottom() + 28;
            break;
        case start_page::RecentlyClosed:
            l.closedY = y;
            l.closed = prefs.showRecentlyClosedInStartPage && !privateMode_ && !bar_.recentlyClosed.empty();
            if (l.closed) {
                l.closedCount = std::min(6, int(bar_.recentlyClosed.size()));
                y = l.closedPill(l.closedCount - 1).bottom() + 28;
            }
            break;
        case start_page::ReadingList:
            l.readingY = y;
            if (prefs.showReadingListInStartPage && !privateMode_) l.readingCount = std::min(6, int(readingList_.size()));
            if (l.readingCount) y = l.readingCard(l.readingCount - 1).bottom() + 28;
            break;
        case start_page::PrivacyReport:
            l.privacyY = y;
            l.privacy = prefs.showPrivacyReportInStartPage && !privateMode_;
            if (l.privacy) y += 50 + Metrics::kPrivacyCardH + 24;
            break;
        case start_page::Count: break;
        }
    }
    l.bottom = y - 24;
    return l;
}

Image SafariumApp::startWallpaper() const {
    if (welcome_ && !welcome_->closing()) return welcome_->preview();
    if (!showBackgroundImg_) return {};
    auto find = [&](const std::string& key) -> Image {
        auto it = images_.find(key);
        return it == images_.end() ? Image{} : it->second;
    };
    if (!settingsStore_.data().customWallpaperPath.empty()) return find("customWallpaper");
    if (selectedWallpaperIdx_ < 0 || selectedWallpaperIdx_ >= int(wallpapers_.size())) return {};
    const auto& id = wallpapers_[selectedWallpaperIdx_].id;
    if (auto full = find("wp_full:" + id)) return full;
    return find("wp_thumb:" + id);
}

bool SafariumApp::startInput(const InputEvent& ev) {
    using E = InputEvent;
    auto& p = startPress_;
    if (!activeTabIsStartPage() || tabOverviewOpen_ || editPopoverOpen_ || bar_.menuOpen() ||
        bar_.editing() || websiteSettingsOpen_ || activeExtensionPopoverIdx_ >= 0) {
        p = {};
        return false;
    }
    const Vec2 point{ev.x, ev.y};
    const bool inside = webBounds().contains(point) && !startPageEditButtonRect().contains(point);
    const auto l = startLayout(startPageVisualScrollY());
    const Rect showAll{l.x + l.width - 84, l.favoritesY, 84, 26};
    if (p.reading || p.suggestion) {
        const int index = p.source;
        if (ev.type == E::KeyDown && ev.keyCode == KeyCode::Escape) p = {};
        else if (ev.type == (p.middle ? E::MiddleMouseUp : E::MouseUp)) {
            auto press = std::exchange(p, {});
            if (press.suggestion) {
                if (inside && index >= 0 && index < l.suggestionCount && frequentSites_[index].url == press.url &&
                    l.suggestionPill(index).contains(point)) {
                    if (press.middle || ev.cmd || ev.ctrl) openFavorite(press.url, true);
                    else navigateActiveTab(press.url, frequentSites_[index].host);
                }
            } else if (inside && l.readingCount) {
                if (index == -4 && l.showReadingList().contains(point)) {
                    setSidebarOpen(true);
                    sidebarMode_ = SidebarMode::ReadingList;
                } else if (index >= 0 && index < l.readingCount && readingList_[index].summary == press.url &&
                           l.readingCard(index).contains(point)) {
                    if (press.middle || ev.cmd || ev.ctrl) openFavorite(press.url, true);
                    else navigateActiveTab(press.url, readingList_[index].title);
                }
            }
        }
        return true;
    }
    if (p.source == -2) {
        if (ev.type == E::MouseUp) {
            p = {};
            if (inside && showAll.contains(point)) startShowAll_ = !startShowAll_;
        }
        return true;
    }
    if (p.source == -3) {
        if (ev.type == E::MouseUp) {
            p = {};
            if (inside && l.closed && l.clearClosedBtn().contains(point)) clearRecentlyClosed();
        }
        return true;
    }
    auto hit = [&](int i) {
        return inside && i < l.count && l.tile(i).contains(point);
    };
    auto badge = [&](int i) {
        auto tile = l.tile(i);
        const float size = Metrics::kFavIconSize * l.width / Metrics::kStartColumnW;
        return inside && favoriteJiggle_.hit(i, {tile.center().x - size / 2, tile.y + 4, size, size}, point);
    };
    if (p.source >= 0) {
        if (ev.type == E::KeyDown && ev.keyCode == KeyCode::Escape) {
            p = {};
            return true;
        }
        const int index = p.source;
        const bool valid = p.closedTab
            ? (index < int(bar_.recentlyClosed.size()) && bar_.recentlyClosed[index].address == p.url)
            : (p.recent ? index < int(recents_.size()) && recents_[index].url == p.url :
                          index < int(favorites_.size()) && favorites_[index].url == p.url);
        if (!valid) { p = {}; return false; }
        if (ev.type == E::MouseMove) {
            if (p.recent || p.closedTab || p.middle || p.badge) return true;
            if (!p.dragging && std::hypot(point.x - p.down.x, point.y - p.down.y) < 5) return true;
            if (!p.dragging) {
                p.dragging = true;
                tileMotion_.resize(favorites_.size());
                if (index < int(tileMotion_.size())) {
                    if (!tileMotion_[index].lift.initialized) tileMotion_[index].lift.snap(0.0f);
                    tileMotion_[index].lift.animateTo(1.0f, 0.18f);
                }
            }
            const auto origin = l.tile(0);
            const float pitch = l.tile(1).x - origin.x;
            const float centerX = point.x - p.grab.x + origin.w * .5f - origin.x;
            const float centerY = point.y - p.grab.y + origin.h * .5f - origin.y;
            int col = std::clamp(int(std::floor(centerX / pitch)), 0, Metrics::kFavCols - 1);
            int row = std::max(0, int(std::floor(centerY / (origin.h + Metrics::kFavRowGap))));
            p.target = std::min(int(favorites_.size()) - 1, row * Metrics::kFavCols + col);
            return true;
        }
        if (ev.type == (p.middle ? E::MiddleMouseUp : E::MouseUp)) {
            auto press = p;
            p = {};
            if (press.dragging) {
                int settledIdx = index;
                if (bookmarksStore_.moveFavorite(index, press.target, press.url)) {
                    if (int(tileMotion_.size()) > std::max(index, press.target)) {
                        auto moving = tileMotion_[index];
                        tileMotion_.erase(tileMotion_.begin() + index);
                        tileMotion_.insert(tileMotion_.begin() + press.target, moving);
                    }
                    settledIdx = press.target;
                    savedPagesChanged();
                }
                if (settledIdx >= 0 && settledIdx < int(tileMotion_.size()) && tileMotion_[settledIdx].lift.initialized)
                    tileMotion_[settledIdx].lift.animateTo(0.0f, 0.22f);
            } else if (press.closedTab) {
                if (inside && l.closed && index < l.closedCount && l.closedPill(index).contains(point))
                    reopenClosedTab(index);
            } else if (press.recent) {
                const Rect cardR = l.card(index);
                const auto& visit = recents_[index];
                const auto pill = recentPill(cardR, recentPillLabel(visit));
                if (inside && l.recent && cardR.contains(point) && pill.contains(point) == press.pill) {
                    if (press.pill && !press.middle) openRecentMenu(visit, pill);
                    else if (press.middle || ev.cmd || ev.ctrl) openFavorite(press.url, true);
                    else navigateActiveTab(press.url, visit.title);
                }
            } else if (press.badge) {
                if (badge(index) && bookmarksStore_.deleteFavorite(index, press.url)) savedPagesChanged();
            } else if (hit(index)) {
                openFavorite(press.url, press.middle || ev.cmd || ev.ctrl);
            }
            return true;
        }
    }
    if (!inside || (ev.type != E::MouseDown && ev.type != E::MiddleMouseDown && ev.type != E::ContextMenu))
        return false;
    for (int i = 0; i < l.count; ++i) {
        bool deleting = ev.type == E::MouseDown && badge(i);
        if (!deleting && !hit(i)) continue;
        p = {};
        if (ev.type == E::ContextMenu) {
            menuIndex_ = i;
            menuUrl_ = favorites_[i].url;
            menuTitle_ = favorites_[i].fullTitle();
            recentPillMenuPages_.clear();
            openWebMenu(startMenu_, {{"Open in New Tab", 1}, {"Open in New Window", 2}, {},
                                     {"Rename", 3}, {"Edit Address…", 4}, {}, {"Copy", 5}, {"Delete", 6}},
                        point, {vpW_, vpH_}, darkMode_, rendererRef_);
            return true;
        }
        p.source = p.target = i;
        p.middle = ev.type == E::MiddleMouseDown;
        p.badge = deleting;
        p.down = point;
        p.grab = {point.x - l.tile(i).x, point.y - l.tile(i).y};
        p.url = favorites_[i].url;
        return true;
    }
    if (ev.type != E::ContextMenu) {
        for (int i = 0; i < l.suggestionCount; ++i) {
            if (!l.suggestionPill(i).contains(point)) continue;
            p = {};
            p.source = i;
            p.suggestion = true;
            p.middle = ev.type == E::MiddleMouseDown;
            p.url = frequentSites_[i].url;
            return true;
        }
    }
    if (l.readingCount && ev.type != E::ContextMenu) {
        if (ev.type == E::MouseDown && l.showReadingList().contains(point)) {
            p = {};
            p.source = -4;
            p.reading = true;
            return true;
        }
        for (int i = 0; i < l.readingCount; ++i) {
            if (!l.readingCard(i).contains(point)) continue;
            p = {};
            p.source = i;
            p.reading = true;
            p.middle = ev.type == E::MiddleMouseDown;
            p.url = readingList_[i].summary;
            return true;
        }
    }
    if (l.closed && (ev.type == E::MouseDown || ev.type == E::MiddleMouseDown)) {
        if (ev.type == E::MouseDown && l.clearClosedBtn().contains(point)) {
            p = {};
            p.source = -3;
            return true;
        }
        for (int i = 0; i < l.closedCount; ++i) {
            if (!l.closedPill(i).contains(point)) continue;
            p = {};
            p.source = i;
            p.closedTab = true;
            p.middle = ev.type == E::MiddleMouseDown;
            p.url = bar_.recentlyClosed[i].address;
            return true;
        }
    }
    if (ev.type != E::MouseDown) return false;
    if (settingsStore_.data().showFavoritesInStartPage && favorites_.empty()) {
        const Rect openBtn{l.x + (l.width - 196.f) * 0.5f, l.favoritesY + 78.f, 196.f, 26.f};
        if (ev.type == E::MouseDown && openBtn.contains(point)) {
            setSidebarOpen(true);
            sidebarMode_ = SidebarMode::Bookmarks;
            return true;
        }
    }
    if (settingsStore_.data().showFavoritesInStartPage && favorites_.size() > 16 &&
        showAll.contains(point)) {
        p.source = -2;
        return true;
    }
    if (l.recent && ev.type != E::ContextMenu) for (int i = 0; i < std::min(3, int(recents_.size())); ++i) {
        if (!l.card(i).contains(point)) continue;
        p = {};
        p.source = i;
        p.recent = true;
        p.middle = ev.type == E::MiddleMouseDown;
        p.pill = recentPill(l.card(i), recentPillLabel(recents_[i])).contains(point);
        p.url = recents_[i].url;
        return true;
    }
    return false;
}

namespace {
Rect editField(Rect sheet) { return {sheet.x + 24, sheet.y + 77, sheet.w - 48, 28}; }
Rect cancelButton(Rect sheet) { return {sheet.right() - 190, sheet.bottom() - 38, 78, 26}; }
Rect saveButton(Rect sheet) { return {sheet.right() - 104, sheet.bottom() - 38, 84, 26}; }
}

bool SafariumApp::favoriteDialogInput(const InputEvent& ev) {
    if (startMenu_.isOpen()) {
        int action = startMenu_.input(ev);
        if (!recentPillMenuPages_.empty()) {
            if (action >= 1 && action <= int(recentPillMenuPages_.size())) {
                const auto page = recentPillMenuPages_[action - 1];
                if (bar_.editing()) bar_.input(InputEvent::signal(InputEvent::Cancel));
                if (ev.cmd || ev.ctrl) openFavorite(page.url, true);
                else if (page.slotId) {
                    const int index = findTabIndexBySlotId(page.slotId);
                    if (index >= 0 && bar_.tabs[index].address == page.url) selectTab(index);
                } else navigateActiveTab(page.url, page.title);
            }
            if (!startMenu_.isOpen()) recentPillMenuPages_.clear();
            return true;
        }
        if (menuIndex_ < 0 || menuIndex_ >= int(favorites_.size()) || favorites_[menuIndex_].url != menuUrl_)
            return true;
        switch (action) {
        case 1: openFavorite(menuUrl_, true); break;
        case 2: {
            auto child = std::make_shared<SafariumApp>(privateMode_, profile_);
            child->navigateActiveTab(menuUrl_);
            openWindow(child, WindowKind::Independent);
            break;
        }
        case 3:
        case 4:
            editingAddress_ = action == 4;
            favoriteEdit_.setText(editingAddress_ ? menuUrl_ : menuTitle_);
            favoriteEdit_.selectAll(time_);
            favoriteSheet_.size = {440, 166};
            favoriteSheet_.margin = 68;
            favoriteSheet_.dismissOnOutsideClick = false;
            favoriteSheet_.open();
            break;
        case 5: setClipboardText(menuUrl_); break;
        case 6: if (bookmarksStore_.deleteFavorite(menuIndex_, menuUrl_)) savedPagesChanged(); break;
        }
        return true;
    }
    if (!favoriteSheet_.isOpen()) return false;
    const auto sheet = favoriteSheet_.frame();
    continueSheetDrag(favoriteSheet_, ev);
    bool save = false;
    if (ev.type == InputEvent::Cancel || ev.type == InputEvent::FocusLost) {
        favoriteDialogPress_ = 0;
        favoriteEdit_.handleMouseUp();
        return true;
    }
    if (ev.type == InputEvent::KeyDown) {
        auto action = favoriteEdit_.handleKey(ev, time_);
        if (action == TextEditAction::Cancelled || ev.keyCode == KeyCode::Escape) {
            favoriteDialogPress_ = 0;
            favoriteSheet_.dismiss();
        }
        save = action == TextEditAction::Submitted;
    } else if (ev.type == InputEvent::MouseDown) {
        favoriteDialogPress_ = 0;
        if (cancelButton(sheet).contains(mouse_)) favoriteDialogPress_ = 1;
        else if (saveButton(sheet).contains(mouse_)) favoriteDialogPress_ = 2;
        else if (favoriteClear_.w && favoriteClear_.contains(mouse_)) favoriteDialogPress_ = 3;
        else if (editField(sheet).contains(mouse_)) favoriteEdit_.handleMouseDown(mouse_.x, ev.clickCount, ev.shift, time_);
        else favoriteSheet_.input(ev);
    } else if (ev.type == InputEvent::MouseMove && favoriteEdit_.mouseSelecting) {
        favoriteEdit_.handleMouseDrag(ev.x, time_);
    } else if (ev.type == InputEvent::MouseUp) {
        favoriteEdit_.handleMouseUp();
        int pressed = std::exchange(favoriteDialogPress_, 0);
        if (pressed == 1 && cancelButton(sheet).contains(mouse_)) favoriteSheet_.dismiss();
        else if (pressed == 2 && saveButton(sheet).contains(mouse_)) save = true;
        else if (pressed == 3 && favoriteClear_.w && favoriteClear_.contains(mouse_)) favoriteEdit_.setText("");
    }
    if (save) {
        auto text = favoriteEdit_.text;
        auto first = text.find_first_not_of(" \r\n\t");
        if (first != std::string::npos) {
            text = text.substr(first, text.find_last_not_of(" \r\n\t") - first + 1);
            std::string url;
            if (editingAddress_) url = BrowserSettingsStore::resolveInputToUrl(settingsStore_.data().effectiveSearchEngine(privateMode_), text);
            if (bookmarksStore_.editFavorite(menuIndex_, menuUrl_, editingAddress_ ? "" : text, url)) savedPagesChanged();
        }
        favoriteSheet_.dismiss();
    }
    return true;
}

void SafariumApp::drawFavoriteDialog(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc) {
    if (!favoriteSheet_.isRendered()) return;
    favoriteSheet_.content = [this, &renderer, tc](const ElementContext& c, DrawList& dl, Rect r, ControlState) {
        putTextCmd(c, dl, editingAddress_ ? "Edit Address" : "Rename Favorite", r.x + 24, r.y + 27,
                   14.5f, FontWeight::Bold, tc.textPrimary, 0, 2);
        auto prompt = editingAddress_ ? "Enter the web address for “" + menuTitle_ + "”." : "Enter a new name for this favorite.";
        putTextCmd(c, dl, prompt, r.x + 24, r.y + 54, 12, FontWeight::Regular, tc.textSecondary, 0, 2,
                   {r.x + 24, r.y + 40, r.w - 48, 30});
        favoriteClear_ = drawTextField(glassPress_.field(c, editField(r)), dl, renderer, tc, editField(r), favoriteEdit_, "", true, {}, -1, 6, -1, -1, 1, true);
        auto cancel = cancelButton(r);
        auto saveBtn = saveButton(r);
        drawGlassCapsuleButton(c, dl, cancel, "Cancel", glassPress_.button(c, cancel, favoriteDialogPress_ == 1));
        drawGlassCapsuleButton(c, dl, saveBtn, editingAddress_ ? "Save" : "Rename",
                               glassPress_.button(c, saveBtn, favoriteDialogPress_ == 2), true);
    };
    favoriteSheet_.draw(ctx, out);
}

namespace {
constexpr float kStartFavFontPt = 11.0f;
constexpr FontWeight kStartFavFontWeight = FontWeight::Regular;

std::string fitStartFavLine(Renderer& renderer, const std::string& text, float maxW) {
    if (text.empty() || renderer.measureTextWidth(text, kStartFavFontPt, kStartFavFontWeight) <= maxW) return text;
    const std::string ell = "…";
    const float ellW = renderer.measureTextWidth(ell, kStartFavFontPt, kStartFavFontWeight);
    size_t cut = text.size();
    while (cut > 0) {
        --cut;
        while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u) --cut;
        if (renderer.measureTextWidth(text.substr(0, cut), kStartFavFontPt, kStartFavFontWeight) + ellW <= maxW)
            return text.substr(0, cut) + ell;
    }
    return ell;
}
}

void SafariumApp::drawStartTiles(const ElementContext& ctx, DrawList& out, Renderer& renderer,
                                 const StartLayout& l, Vec4 clip) {
    const bool wallpaper = bool(startWallpaper());
    const bool dark = wallpaper || ctx.darkMode;
    const Vec4 ink = dark ? Vec4::rgba(1.f, 1.f, 1.f, .90f) : Vec4::hex(0x1d1d1f);
    if (favorites_.empty()) {
        const auto* activeProf = (!privateMode_ && profile_ && profile_->profiles.isEnabled())
            ? profile_->profiles.activeOrDefault(activeProfileId_) : nullptr;
        const std::string prompt = (activeProf && !activeProf->isPersonal() && !activeProf->name.empty())
            ? ("Drag here to add to “" + activeProf->name + "” Favorites.")
            : std::string("Drag here to add to Favorites.");
        const Vec4 promptInk = dark ? Vec4::rgba(1.f, 1.f, 1.f, .52f) : Vec4::rgba(0.f, 0.f, 0.f, .44f);
        putTextCmd(ctx, out, prompt, l.x + l.width * 0.5f, l.favoritesY + 52.f, 16.f,
                   FontWeight::Semibold, promptInk, 1, 1, clip);
        const Rect openBtn{std::floor(l.x + (l.width - 196.f) * 0.5f), l.favoritesY + 78.f, 196.f, 26.f};
        const bool hov = openBtn.contains(mouse_);
        const Vec4 btnBg = dark ? Vec4::rgba(1.f, 1.f, 1.f, hov ? .18f : .12f)
                                : Vec4::rgba(0.f, 0.f, 0.f, hov ? .14f : .09f);
        out.uiMainRects.push_back(makeRectCmd(ctx, openBtn, 6.f, btnBg, {}, 0.f, {}, 0, 0, clip));
        putTextCmd(ctx, out, "Open Bookmarks in Sidebar", openBtn.center().x, openBtn.center().y,
                   12.5f, FontWeight::Regular, dark ? Vec4::rgba(1.f, 1.f, 1.f, .86f) : Vec4::rgba(0.f, 0.f, 0.f, .76f),
                   1, 1, clip);
        return;
    }
    const auto& press = startPress_;
    tileMotion_.resize(favorites_.size());
    const int dragged = press.dragging ? press.source : -1;
    const float expansion = startFavoritesExpansion_.initialized ? startFavoritesExpansion_.value : 0.f;
    const int drawCount = expansion > 0.001f ? int(favorites_.size()) : l.count;
    auto drawTile = [&](int i) {
        const float alpha = i < 16 ? 1.f : expansion;
        if (alpha <= .001f) return;
        int slot = i;
        if (dragged >= 0) {
            if (i > dragged && i <= press.target) --slot;
            if (i < dragged && i >= press.target) ++slot;
        }
        auto cell = l.tile(slot);
        auto& motion = tileMotion_[i];
        auto place = [&](TimedFloat& axis, float target, float grab) {
            if (i == dragged || ctx.reducedMotion) axis.snap(i == dragged ? grab : target);
            else if (!axis.initialized || std::abs(axis.target - target) > .01f) axis.animateTo(target, .22f);
            return axis.value;
        };
        cell.x = l.x + place(motion.x, cell.x - l.x, mouse_.x - press.grab.x - l.x);
        cell.y = l.favoritesY + place(motion.y, cell.y - l.favoritesY, mouse_.y - press.grab.y - l.favoritesY);
        const float liftTarget = (i == dragged) ? 1.0f : 0.0f;
        if (!motion.lift.initialized) motion.lift.snap(liftTarget);
        else if (std::abs(motion.lift.target - liftTarget) > 0.001f)
            motion.lift.animateTo(liftTarget, i == dragged ? 0.18f : 0.22f);
        const float lift = motion.lift.value;
        if (cell.bottom() + 28.f < clip.y || cell.y - 20.f > clip.y + clip.w) return;
        float scale = l.width / Metrics::kStartColumnW;
        float size = Metrics::kFavIconSize * scale;
        Rect icon{cell.center().x - size * .5f, cell.y + 4, size, size};
        const float radius = size * 0.33f;
        const auto& f = favorites_[i];
        const bool elevated = (i == dragged || lift > 0.004f);
        int layer = elevated ? 2 : 1;
        auto& rects = elevated ? out.uiOverlayRects : out.uiMainRects;
        const float topClipY = elevated ? std::max(clip.y, pageTop()) : clip.y;
        const Vec4 effClip = {clip.x, topClipY, clip.z, std::max(0.0f, clip.y + clip.w - topClipY)};
        if (lift > 0.004f) {
            const float sScale = size / Metrics::kFavIconSize;
            const float inset = 5.0f * sScale;
            const Rect shadowR = icon.inset(inset);
            const float shadowRad = std::max(4.0f, radius - inset);
            const float shadowBlur = (10.0f + 8.0f * lift) * sScale;
            const float shadowOffY = 5.0f * sScale * lift;
            const float shadowAlpha = (dark ? 0.42f : 0.28f) * lift * alpha;
            rects.push_back(makeRectCmd(ctx, shadowR, shadowRad, {}, {}, 0.0f,
                                        Vec4::rgba(0.0f, 0.0f, 0.0f, shadowAlpha),
                                        shadowBlur, shadowOffY, effClip));
        }
        drewFavorites_ = true;
        const auto pose = i == dragged ? FavoritePose{} : favoriteJiggle_.pose(i);
        Rect visual = icon;
        visual.x += pose.offset.x;
        visual.y += pose.offset.y;
        drawDomainIcon(ctx, out, renderer, f.domain, f.monogram, f.brandColor, visual, radius, layer, effClip, alpha, true, pose.angle);
        if (i == press.source && !press.recent && !press.closedTab && !press.reading && !press.suggestion && !press.middle && !press.dragging && !press.badge && cell.contains(mouse_))
            rects.push_back(makeRectCmd(ctx, visual, radius, Vec4::rgba(0, 0, 0, dark ? .30f : .22f), {}, 0, {}, 0, 0, effClip));
        drawFavoriteBadge(ctx, out, pose, icon, dark, false, effClip, alpha);
        const Vec4 labelColor = Vec4::rgba(ink.x, ink.y, ink.z, ink.w * alpha);
        const float maxLabelW = std::max(cell.w, size + 10.0f);
        const std::string full = f.fullTitle();
        auto emitLabel = [&](const std::string& txt, float ly) {
            putTextCmd(ctx, out, txt, icon.center().x, ly, kStartFavFontPt, kStartFavFontWeight, labelColor, 1, layer, effClip);
            out.texts.back().toolbarCoverage = true;
        };
        if (renderer.measureTextWidth(full, kStartFavFontPt, kStartFavFontWeight) <= maxLabelW) {
            emitLabel(full, icon.bottom() + 14.0f);
        } else {
            size_t bestSpace = std::string::npos;
            for (size_t sp = full.find(' '); sp != std::string::npos; sp = full.find(' ', sp + 1)) {
                if (renderer.measureTextWidth(full.substr(0, sp), kStartFavFontPt, kStartFavFontWeight) <= maxLabelW)
                    bestSpace = sp;
                else break;
            }
            if (bestSpace != std::string::npos) {
                const std::string l1 = full.substr(0, bestSpace);
                const std::string l2 = fitStartFavLine(renderer, full.substr(bestSpace + 1), maxLabelW);
                emitLabel(l1, icon.bottom() + 14.0f);
                emitLabel(l2, icon.bottom() + 28.0f);
            } else {
                const std::string l1 = fitStartFavLine(renderer, full, maxLabelW);
                emitLabel(l1, icon.bottom() + 14.0f);
            }
        }
    };
    auto isSettling = [&](int i) {
        return i < int(tileMotion_.size()) && tileMotion_[i].lift.initialized && tileMotion_[i].lift.value > 0.004f;
    };
    for (int i = 0; i < drawCount; ++i) if (i != dragged && !isSettling(i)) drawTile(i);
    for (int i = 0; i < drawCount; ++i) if (i != dragged && isSettling(i)) drawTile(i);
    if (dragged >= 0 && dragged < drawCount) drawTile(dragged);
}

} // namespace safarium
