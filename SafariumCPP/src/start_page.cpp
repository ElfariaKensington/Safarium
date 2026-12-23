#include "safarium_app.hpp"
#include <algorithm>
#include <cmath>

namespace safarium {
using namespace lg;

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

Rect SafariumApp::recentPill(Rect card) const {
    const float w = rendererRef_ ? rendererRef_->measureTextWidth("1 Tab", 10.5f, FontWeight::Semibold) : 24;
    return {card.x + 14.5f, card.bottom() - 34, w + 26.5f, 22};
}

SafariumApp::StartLayout SafariumApp::startLayout(float offsetY) const {
    StartLayout l{};
    const auto pane = contentBounds();
    l.width = std::max(1.f, std::min(Metrics::kStartColumnW, pane.w - 48));
    l.x = pane.x + (pane.w - l.width) * .5f;
    l.top = pageTop() + Metrics::kStartTopPadding - offsetY;
    l.favoritesY = l.top + (privateMode_ ? 140 + 24 : 0);
    l.recentY = l.favoritesY;
    if (showFavorites_) {
        const int collapsed = std::min(16, int(favorites_.size()));
        const int expanded = int(favorites_.size());
        const bool wantsExpanded = startShowAll_ || startPress_.dragging;
        l.count = wantsExpanded ? expanded : collapsed;
        const float progress = startFavoritesExpansion_.initialized ? startFavoritesExpansion_.value : 0;
        const float compactBottom = l.tile(std::max(0, collapsed - 1)).bottom();
        const float fullBottom = l.tile(std::max(0, expanded - 1)).bottom();
        l.recentY = lerpf(compactBottom, fullBottom, progress) + 24;
    }
    l.recent = showRecentlyViewed_ && (!privateMode_ || !recents_.empty());
    l.privacy = showPrivacyReport_ && !privateMode_;
    l.privacyY = l.recentY + (l.recent ? 50 + (recents_.empty() ? 0 : Metrics::kRecentCardH) + 24 : 0);
    return l;
}

Image SafariumApp::startWallpaper() const {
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
    if (p.source == -2) {
        if (ev.type == E::MouseUp) {
            p = {};
            if (inside && showAll.contains(point)) startShowAll_ = !startShowAll_;
        }
        return true;
    }
    auto hit = [&](int i) {
        return inside && i < l.count && l.tile(i).contains(point);
    };
    auto badge = [&](int i) {
        auto tile = l.tile(i);
        return inside && startOption_ && Rect{tile.x - 5, tile.y - 5, 30, 30}.contains(point);
    };
    if (p.source >= 0) {
        if (ev.type == E::KeyDown && ev.keyCode == KeyCode::Escape) {
            p = {};
            return true;
        }
        const int index = p.source;
        const bool valid = p.recent ? index < int(recents_.size()) && recents_[index].url == p.url :
                                      index < int(favorites_.size()) && favorites_[index].url == p.url;
        if (!valid) { p = {}; return false; }
        if (ev.type == E::MouseMove) {
            if (p.recent || p.middle || p.badge) return true;
            if (!p.dragging && std::hypot(point.x - p.down.x, point.y - p.down.y) < 5) return true;
            p.dragging = true;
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
                if (bookmarksStore_.moveFavorite(index, press.target, press.url)) {
                    if (int(tileMotion_.size()) > std::max(index, press.target)) {
                        auto moving = tileMotion_[index];
                        tileMotion_.erase(tileMotion_.begin() + index);
                        tileMotion_.insert(tileMotion_.begin() + press.target, moving);
                    }
                    savedPagesChanged();
                }
            } else if (press.recent) {
                if (inside && l.card(index).contains(point)) navigateActiveTab(press.url, recents_[index].title);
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
            startMenu_.open(point, {{"Open in New Tab", 1}, {"Open in New Window", 2}, {},
                                    {"Rename", 3}, {"Edit Address…", 4}, {}, {"Copy", 5}, {"Delete", 6}}, vpW_, vpH_);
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
    if (ev.type != E::MouseDown) return false;
    if (showFavorites_ && favorites_.size() > 16 &&
        showAll.contains(point)) {
        p.source = -2;
        return true;
    }
    if (l.recent) for (int i = 0; i < std::min(3, int(recents_.size())); ++i) {
        if (!l.card(i).contains(point)) continue;
        p = {};
        p.source = i;
        p.recent = true;
        p.pill = recentPill(l.card(i)).contains(point);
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
        favoriteClear_ = drawTextField(c, dl, renderer, tc, editField(r), favoriteEdit_, "", true, {}, -1, 6, -1, -1, 1, true);
        auto cancel = cancelButton(r);
        auto saveBtn = saveButton(r);
        ControlState cancelSt{}, saveSt{};
        cancelSt.hovered = cancel.contains(mouse_);
        cancelSt.pressed = cancelSt.hovered && favoriteDialogPress_ == 1;
        saveSt.hovered = saveBtn.contains(mouse_);
        saveSt.pressed = saveSt.hovered && favoriteDialogPress_ == 2;
        drawPushButton(c, dl, cancel, "Cancel", tc.borderedIdle,
                       tc.textPrimary, {}, true, 7, nullptr, cancelSt);
        drawPushButton(c, dl, saveBtn, editingAddress_ ? "Save" : "Rename", tc.accentBlue,
                       Vec4::rgba(1, 1, 1, 1), {}, true, 7, nullptr, saveSt);
    };
    favoriteSheet_.draw(ctx, out);
}

namespace {
constexpr float kStartFavFontPt = 11.8f;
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
    const Vec4 ink = dark ? Vec4::rgba(1.f, 1.f, 1.f, .88f) : Vec4::rgba(0.11f, 0.11f, 0.12f, 0.92f);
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
            if (i == dragged) axis.snap(grab);
            else if (!axis.initialized || std::abs(axis.target - target) > .01f) axis.animateTo(target, .22f);
            return axis.value;
        };
        cell.x = l.x + place(motion.x, cell.x - l.x, mouse_.x - press.grab.x - l.x);
        cell.y = l.favoritesY + place(motion.y, cell.y - l.favoritesY, mouse_.y - press.grab.y - l.favoritesY);
        if (cell.bottom() < clip.y || cell.y > clip.y + clip.w) return;
        float scale = l.width / Metrics::kStartColumnW;
        float size = Metrics::kFavIconSize * scale;
        Rect icon{cell.center().x - size * .5f, cell.y + 4, size, size};
        const float radius = size * 0.33f;
        const auto& f = favorites_[i];
        int layer = i == dragged ? 2 : 1;
        auto& rects = i == dragged ? out.uiOverlayRects : out.uiMainRects;
        drawDomainIcon(ctx, out, renderer, f.domain, f.monogram, f.brandColor, icon, radius, layer, clip, alpha, true);
        if (i == press.source && !press.recent && !press.middle && !press.dragging && !press.badge && cell.contains(mouse_))
            rects.push_back(makeRectCmd(ctx, icon, radius, Vec4::rgba(0, 0, 0, dark ? .30f : .22f), {}, 0, {}, 0, 0, clip));
        if (startOption_ && i != dragged) {
            Rect badge{cell.x, cell.y, 20, 20};
            auto fill = dark ? Vec4::rgba(.94f, .94f, .96f, .96f) : Vec4::rgba(.2f, .2f, .22f, .9f);
            out.uiOverlayRects.push_back(makeRectCmd(ctx, badge, 10, fill, {}, 0, {}, 0, 0, clip));
            putTextCmd(ctx, out, "sf:xmark", badge.center().x, badge.center().y, 9, FontWeight::Bold,
                       dark ? Vec4::rgba(.14f, .14f, .16f, .95f) : Vec4::rgba(1, 1, 1, .96f), 1, 2, clip);
        }
        const Vec4 labelColor = Vec4::rgba(ink.x, ink.y, ink.z, ink.w * alpha);
        const float maxLabelW = std::max(cell.w, size + 10.0f);
        const std::string full = f.fullTitle();
        if (renderer.measureTextWidth(full, kStartFavFontPt, kStartFavFontWeight) <= maxLabelW) {
            putTextCmd(ctx, out, full, icon.center().x, icon.bottom() + 14.0f,
                       kStartFavFontPt, kStartFavFontWeight, labelColor, 1, layer, clip);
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
                putTextCmd(ctx, out, l1, icon.center().x, icon.bottom() + 14.0f, kStartFavFontPt, kStartFavFontWeight, labelColor, 1, layer, clip);
                putTextCmd(ctx, out, l2, icon.center().x, icon.bottom() + 28.0f, kStartFavFontPt, kStartFavFontWeight, labelColor, 1, layer, clip);
            } else {
                const std::string l1 = fitStartFavLine(renderer, full, maxLabelW);
                putTextCmd(ctx, out, l1, icon.center().x, icon.bottom() + 14.0f, kStartFavFontPt, kStartFavFontWeight, labelColor, 1, layer, clip);
            }
        }
    };
    for (int i = 0; i < drawCount; ++i) if (i != dragged) drawTile(i);
    if (dragged >= 0 && dragged < l.count) drawTile(dragged);
}

} // namespace safarium
