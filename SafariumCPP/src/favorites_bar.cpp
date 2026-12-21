#include "safarium_app.hpp"
#include <algorithm>
#include <cmath>

namespace safarium {
using namespace lg;

namespace {
constexpr float labelSize = 11;
constexpr auto weight = FontWeight::Regular;

std::string truncateTitle(Renderer& renderer, const std::string& text, float width) {
    // Binary search on character boundaries so the ellipsis never splits UTF-8.
    size_t lo = 0, hi = text.size();
    while (lo < hi) {
        auto end = (lo + hi + 1) / 2;
        while (end < text.size() && (text[end] & 0xc0) == 0x80) ++end;
        if (renderer.measureTextWidth(text.substr(0, end) + "…", labelSize, weight) <= width) lo = end;
        else {
            --end;
            while (end && (text[end] & 0xc0) == 0x80) --end;
            hi = end;
        }
    }
    return text.substr(0, lo) + "…";
}
} // namespace

void SafariumApp::drawFavoritesBar(const ElementContext& ctx, DrawList& out, Renderer& renderer) {
    const auto pane = contentBounds();
    const float top = Metrics::kToolbarHeight + stripHeight_, y = top + 2;
    const bool dark = ctx.darkMode;
    auto ink = [dark](float alpha) {
        return dark ? Vec4::rgba(1, 1, 1, alpha) : Vec4::rgba(0, 0, 0, alpha);
    };
    auto fill = [&](Rect r, float radius, Vec4 color) {
        out.uiMainRects.push_back(makeRectCmd(ctx, r, radius, color));
    };
    fill({pane.x, top, pane.w, 1}, 0, ink(dark ? .065f : .055f));
    if (!findBarOpen_ && !findBarHiding_)
        fill({pane.x, chromeBottom() - .5f, pane.w, .5f}, 0,
             Vec4::rgba(0, 0, 0, dark ? .24f : activeTabIsStartPage() ? .14f : .105f));

    auto buttonInk = [&](Rect r, FavoriteTarget target, std::string_view url = {}) {
        bool hover = r.contains(mouse_) && !favoritesMenu_.isOpen() && !bar_.menuOpen();
        const bool pressed = pressedFavorite_ == target && pressedFavoriteURL_ == url;
        if (hover) fill(r, 6, ink(pressed ? (dark ? .24f : .15f) : (dark ? .14f : .075f)));
        if (target == FavoriteTarget::Item) return ink(dark ? (hover ? 1.f : .84f) : (hover ? .86f : .52f));
        return ink(dark ? (hover ? .96f : .72f) : (hover ? .82f : .50f));
    };
    favoritesGrid_ = {pane.x + 7.5f, y, 29, 24};
    auto grid = buttonInk(favoritesGrid_, FavoriteTarget::Grid);
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 4; ++col)
            fill({favoritesGrid_.center().x - 5.6f + col * 3.2f,
                  favoritesGrid_.center().y - 4.f + row * 3.2f, 1.65f, 1.65f}, .825f, grid);

    favoriteButtons_.clear();
    favoritesOverflow_ = {};
    float x = pane.x + 41.5f;
    const float limit = pane.right() - 4;
    for (size_t i = 0; i < favorites_.size(); ++i) {
        const auto& site = favorites_[i];
        auto title = site.fullTitle();
        if (title.empty()) title = BrowserSettingsStore::extractHost(site.url);
        if (title.empty()) title = site.url;
        const float measured = std::ceil(renderer.measureTextWidth(title, labelSize, weight)) + 1;
        constexpr float padding = 7.5f + 16 + 6 + 6.5f;
        const float w = std::min(210.f, padding + measured);
        if (x + w > limit - (i + 1 == favorites_.size() ? 0 : 28)) {
            favoritesOverflow_ = {limit - 24, y, 24, 24};
            auto color = buttonInk(favoritesOverflow_, FavoriteTarget::Overflow);
            putTextCmd(ctx, out, "sf:chevron.right.2", favoritesOverflow_.center().x,
                       y + 12, 10.5f, FontWeight::Medium, color, 1, 1);
            break;
        }
        Rect frame{x, y, w, 24};
        favoriteButtons_.push_back(frame);
        auto color = buttonInk(frame, FavoriteTarget::Item, site.url);
        Rect icon{x + 7.5f, y + 4, 16, 16};
        auto it = images_.find("ico:" + site.domain);
        if (it != images_.end() && it->second) {
            ImageStyle style;
            style.radius = 3.5f;
            if (lightBackedIcons_.contains(site.domain)) {
                fill(icon, 8, Vec4::rgba(1, 1, 1, .96f));
                icon = icon.inset(2);
                style.radius = 0;
            }
            out.drawImage(it->second, icon, style);
        } else {
            putTextCmd(ctx, out, "sf:globe", icon.center().x, icon.center().y, 13, weight, color, 1, 1);
        }
        if (measured > w - padding) title = truncateTitle(renderer, title, w - padding);
        putTextCmd(ctx, out, title, icon.right() + 6, frame.center().y, labelSize, weight, color, 0, 1);
        x += w + 3;
    }
}

void SafariumApp::openFavorite(std::string url, bool newTab) {
    if (url.empty()) return;
    if (newTab) {
        // The URL is already known. Do not load the new-tab homepage first.
        bar_.tabs.push_back({"Start Page", {}});
        selectTab(int(bar_.tabs.size()) - 1);
    }
    navigateActiveTab(url);
}

bool SafariumApp::handleFavoritesInput(const InputEvent& ev) {
    using E = InputEvent;
    const Vec2 point{ev.x, ev.y};
    const bool inside = point.x >= contentBounds().x && point.y >= Metrics::kToolbarHeight + stripHeight_ && point.y < chromeBottom();
    if (ev.type == E::MouseMove) return pressedFavorite_ != FavoriteTarget::None;
    if (ev.type != E::MouseDown && ev.type != E::MouseUp) return false;
    if (!inside && pressedFavorite_ == FavoriteTarget::None) return false;
    FavoriteTarget target = FavoriteTarget::None;
    std::string url;
    if (inside) {
        if (favoritesGrid_.contains(point)) target = FavoriteTarget::Grid;
        else if (favoritesOverflow_.w && favoritesOverflow_.contains(point)) target = FavoriteTarget::Overflow;
        else for (size_t i = 0; i < std::min(favoriteButtons_.size(), favorites_.size()); ++i) {
            if (!favoriteButtons_[i].contains(point)) continue;
            target = FavoriteTarget::Item;
            url = favorites_[i].url;
            break;
        }
    }
    if (ev.type == E::MouseDown) {
        pressedFavorite_ = target;
        pressedFavoriteURL_ = url;
        findBarFocused_ = bookmarkSearchFocused_ = historySearchFocused_ = false;
        return true;
    }
    const auto pressed = pressedFavorite_;
    pressedFavorite_ = FavoriteTarget::None;
    if (target != pressed || url != pressedFavoriteURL_) return true;
    if (target == FavoriteTarget::Grid) navigateActiveTab("safarium://start");
    if (target == FavoriteTarget::Item) openFavorite(url, ev.cmd || ev.ctrl);
    if (target == FavoriteTarget::Overflow) {
        std::vector<ContextMenu::Item> items;
        for (size_t i = favoriteButtons_.size(); i < favorites_.size(); ++i) {
            const auto& site = favorites_[i];
            auto title = site.fullTitle();
            ContextMenu::Item item{title.empty() ? site.url : title, int(i + 1)};
            item.reserveIcon = true;
            if (images_.contains("ico:" + site.domain)) item.artwork = makeDomainArtwork(site.domain);
            items.push_back(std::move(item));
        }
        if (!items.empty()) favoritesMenu_.open({favoritesOverflow_.x, favoritesOverflow_.bottom() + 4},
                                                std::move(items), vpW_, vpH_, false);
    }
    return true;
}
} // namespace safarium
