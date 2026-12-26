#include "safarium_app.hpp"
#include "welcome.hpp"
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

Rect SafariumApp::StartLayout::closedPill(int index) const {
    const float w = (width - 8.0f) * 0.5f;
    return {x + (index % 2) * (w + 8.0f), closedY + 39.0f + (index / 2) * 48.0f, w, 40.0f};
}

Rect SafariumApp::StartLayout::clearClosedBtn() const {
    return {x + width - 74.0f, closedY, 74.0f, 24.0f};
}

Rect SafariumApp::recentPill(Rect card, int tabCount) const {
    const int cnt = std::max(1, tabCount);
    const std::string label = std::to_string(cnt) + (cnt == 1 ? " Tab" : " Tabs");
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
    l.favoritesY = l.top + (privateMode_ ? 140 + 24 : 0);
    l.recentY = l.favoritesY;
    if (showFavorites_) {
        if (favorites_.empty()) {
            l.count = 0;
            l.recentY = l.favoritesY + 132.f;
        } else {
            const int collapsed = std::min(16, int(favorites_.size()));
            const int expanded = int(favorites_.size());
            const bool wantsExpanded = startShowAll_ || startPress_.dragging;
            l.count = wantsExpanded ? expanded : collapsed;
            const float progress = startFavoritesExpansion_.initialized ? startFavoritesExpansion_.value : 0;
            const float compactBottom = l.tile(std::max(0, collapsed - 1)).bottom();
            const float fullBottom = l.tile(std::max(0, expanded - 1)).bottom();
            l.recentY = lerpf(compactBottom, fullBottom, progress) + 24;
        }
    }
    l.recent = showRecentlyViewed_ && (!privateMode_ || !recents_.empty());
    l.closedY = l.recentY + (l.recent ? 50 + (recents_.empty() ? 0 : Metrics::kRecentCardH) + 24 : 0);
    l.closed = showRecentlyClosed_ && !privateMode_ && !bar_.recentlyClosed.empty();
    l.closedCount = l.closed ? std::min(6, int(bar_.recentlyClosed.size())) : 0;
    const int closedRows = (l.closedCount + 1) / 2;
    const float closedH = 39.0f + closedRows * 40.0f + std::max(0, closedRows - 1) * 8.0f;
    l.privacy = showPrivacyReport_ && !privateMode_;
    l.privacyY = l.closedY + (l.closed ? closedH + 28.0f : 0.0f);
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
        return inside && startOption_ && Rect{tile.x - 5, tile.y - 5, 30, 30}.contains(point);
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
                if (inside && cardR.contains(point)) {
                    navigateActiveTab(press.url, recents_[index].title);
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
            startMenuForRecentPill_ = false;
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
    if (showFavorites_ && favorites_.empty()) {
        const Rect openBtn{l.x + (l.width - 196.f) * 0.5f, l.favoritesY + 78.f, 196.f, 26.f};
        if (ev.type == E::MouseDown && openBtn.contains(point)) {
            setSidebarOpen(true);
            sidebarMode_ = SidebarMode::Bookmarks;
            return true;
        }
    }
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
        p.pill = recentPill(l.card(i), recents_[i].tabCount).contains(point);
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
        if (startMenuForRecentPill_) {
            if (!startMenu_.isOpen()) startMenuForRecentPill_ = false;
            if (action >= 1 && action <= int(recentPillMenuPages_.size())) {
                const auto page = recentPillMenuPages_[action - 1];
                if (ev.cmd || ev.ctrl) openFavorite(page.url, true);
                else navigateActiveTab(page.url, page.title);
            }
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
            if (i == dragged) axis.snap(grab);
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
        drawDomainIcon(ctx, out, renderer, f.domain, f.monogram, f.brandColor, icon, radius, layer, effClip, alpha, true);
        if (i == press.source && !press.recent && !press.closedTab && !press.middle && !press.dragging && !press.badge && cell.contains(mouse_))
            rects.push_back(makeRectCmd(ctx, icon, radius, Vec4::rgba(0, 0, 0, dark ? .30f : .22f), {}, 0, {}, 0, 0, effClip));
        if (startOption_ && i != dragged) {
            Rect badge{cell.x, cell.y, 20, 20};
            auto fill = dark ? Vec4::rgba(.94f, .94f, .96f, .96f) : Vec4::rgba(.2f, .2f, .22f, .9f);
            out.uiOverlayRects.push_back(makeRectCmd(ctx, badge, 10, fill, {}, 0, {}, 0, 0, effClip));
            putTextCmd(ctx, out, "sf:xmark", badge.center().x, badge.center().y, 9, FontWeight::Bold,
                       dark ? Vec4::rgba(.14f, .14f, .16f, .95f) : Vec4::rgba(1, 1, 1, .96f), 1, 2, effClip);
        }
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
