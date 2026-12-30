#include "safarium_app.hpp"
#include "welcome.hpp"
#ifdef __APPLE__
#include "external_open_mac.hpp"
#endif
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
        if (pages) pages->push_back({tab.title.empty() ? visit.domain : tab.title, tab.address, webTabs_[i].slotId, "Today"});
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

namespace {
struct RecentDetailGeom {
    Rect header;
    Rect backBtn;
    Rect moreBtn;
    Rect openAllBtn;
    float cardsTop = 0.f;
    int columns = 1;
    float colGap = 16.f;
    float rowGap = 16.f;
    float cardW = 0.f;
    float cardH = 108.f;
    int rowAt(float y) const {
        return std::max(0, int(std::floor((y - cardsTop) / (cardH + rowGap))));
    }
    Rect card(int i) const {
        const int col = i % columns;
        const int row = i / columns;
        return {header.x + float(col) * (cardW + colGap),
                cardsTop + float(row) * (cardH + rowGap), cardW, cardH};
    }
};

RecentDetailGeom computeRecentDetailGeom(Rect area, bool inAddressPopover, Renderer* renderer) {
    RecentDetailGeom g{};
    const float headerH = inAddressPopover ? 32.f : 36.f;
    g.header = {area.x, area.y, area.w, headerH};
    const float backSz = inAddressPopover ? 24.f : 26.f;
    g.backBtn = {area.x, area.y + (headerH - backSz) * 0.5f, backSz, backSz};
    const float moreSz = 26.f;
    g.moreBtn = {area.right() - moreSz, area.y + (headerH - moreSz) * 0.5f, moreSz, moreSz};
    const float openAllW = renderer ? renderer->measureTextWidth("Open All", 13.5f, FontWeight::Medium) + 12.f : 68.f;
    g.openAllBtn = {g.moreBtn.x - 6.f - openAllW, area.y + (headerH - 26.f) * 0.5f, openAllW, 26.f};
    g.columns = inAddressPopover ? 1 : (area.w >= 560.f ? 2 : 1);
    g.colGap = 16.f;
    g.rowGap = inAddressPopover ? 12.f : 16.f;
    g.cardH = inAddressPopover ? 104.f : 108.f;
    g.cardW = (area.w - float(g.columns - 1) * g.colGap) / float(g.columns);
    g.cardsTop = g.header.bottom() + (inAddressPopover ? 16.f : 22.f);
    return g;
}

Vec4 mixColor(Vec4 a, Vec4 b, float t) {
    return {lerpf(a.x, b.x, t), lerpf(a.y, b.y, t), lerpf(a.z, b.z, t), lerpf(a.w, b.w, t)};
}
} // namespace

void SafariumApp::refreshRecentDetailPages(RecentDetailState& detail) const {
    if (!detail.open || detail.domain.empty()) return;
    RecentVisit probe;
    probe.domain = detail.domain;
    std::vector<RecentVisit::Page> pages;
    // Live tabs can change independently of history. Reuse the history snapshot
    // between store updates, but always check whether live tabs took precedence.
    const bool live = recentTabs(probe, &pages) != 0;
    if (!live && detail.historyLoaded) return;
    detail.historyLoaded = !live;
    if (!live) {
        auto it = std::find_if(recents_.begin(), recents_.end(),
                               [&](const RecentVisit& v) { return v.domain == detail.domain; });
        if (it != recents_.end()) {
            pages = it->pages;
            if (pages.empty() && !it->url.empty()) {
                pages.push_back({it->title.empty() ? it->domain : it->title, it->url, 0,
                                 it->timeAgo.empty() ? "Today" : it->timeAgo});
            }
        }
    }
    // A background load or another window can change the list during a press.
    // Duplicate URLs still identify distinct live tabs.
    const int i = detail.pressedIndex;
    if (i >= 0 && (i >= int(pages.size()) || i >= int(detail.pages.size()) ||
                   pages[i].url != detail.pages[i].url || pages[i].slotId != detail.pages[i].slotId))
        detail.cancelPress();
    detail.pages = std::move(pages);
}

void SafariumApp::openRecentDetail(const RecentVisit& visit, bool inAddressPopover) {
    auto& detail = inAddressPopover ? addressRecentDetail_ : startRecentDetail_;
    const bool wasClosed = !detail.open;
    detail.open = true;
    detail.historyLoaded = false;
    detail.domain = visit.domain;
    detail.title = visit.domain.empty() ? visit.title : visit.domain;
    detail.brandColor = visit.brandColor;
    detail.cancelPress();
    refreshRecentDetailPages(detail);
    if (inAddressPopover) {
        if (wasClosed) {
            if (detail.savedOverviewScrollY <= 0.f)
                detail.savedOverviewScrollY = std::max(0.f, bar_.addressPanelScrollY());
            bar_.resetAddressPanelScroll();
        }
    } else {
        if (wasClosed) {
            detail.savedOverviewScrollY = startScroll_.offset().y;
            finishNativeWheel();
            elastic_.resetImmediately();
            startScroll_.scrollTo({0.f, 0.f});
            startScroll_.tick(0);
            scrollY_ = 0.f;
        }
    }
    if (prefersReducedMotion()) detail.progress.snap(1.f);
    else detail.progress.target = 1.f;
    if (inAddressPopover) updateAddressFavoritesHeight();
    wakeDisplay();
}

void SafariumApp::closeRecentDetail(bool inAddressPopover, bool instant) {
    auto& detail = inAddressPopover ? addressRecentDetail_ : startRecentDetail_;
    const bool wasOpen = detail.open;
    if (wasOpen) detail.closingScrollY = inAddressPopover ? bar_.addressPanelScrollY() : startPageVisualScrollY();
    detail.open = false;
    detail.cancelPress();
    if (recentDetailMenuOpen_ && recentDetailMenuFromAddress_ == inAddressPopover) {
        startMenu_.close();
        recentDetailMenuOpen_ = false;
    }
    if (instant || prefersReducedMotion()) {
        detail.progress.snap(0.f);
    } else {
        detail.progress.target = 0.f;
    }
    if (!inAddressPopover && wasOpen) {
        finishNativeWheel();
        elastic_.resetImmediately();
        // ScrollView clamps at scrollTo time. Use the returning overview's
        // extent before restoring its offset, even when the detail fitted.
        startScroll_.contentSize.y = startOverviewContentHeight(startLayout(0));
        startScroll_.scrollTo({0.f, detail.savedOverviewScrollY});
        startScroll_.tick(0);
        scrollY_ = startScroll_.offset().y;
    } else if (inAddressPopover && wasOpen) {
        bar_.resetAddressPanelScroll();
    }
    if (inAddressPopover) {
        if (bar_.editing() && addressRows_.empty()) updateAddressFavoritesHeight();
        else detail.savedOverviewScrollY = 0.f;
    }
    if (instant) detail.pages.clear();
    wakeDisplay();
}

float SafariumApp::startOverviewContentHeight(const StartLayout& layout) const {
    return std::max(startScroll_.frame.h, layout.bottom + 64.f - pageTop());
}

float SafariumApp::startRecentDetailContentHeight(float colW) const {
    const int n = std::max(1, int(startRecentDetail_.pages.size()));
    const int cols = colW >= 560.f ? 2 : 1;
    const int rows = (n + cols - 1) / cols;
    return 36.f + 22.f + float(rows) * 108.f + float(std::max(0, rows - 1)) * 16.f;
}

float SafariumApp::addressRecentDetailHeight() const {
    const int n = std::max(1, int(addressRecentDetail_.pages.size()));
    return 20.f + 32.f + 16.f + float(n) * 104.f + float(std::max(0, n - 1)) * 12.f + 20.f;
}

void SafariumApp::openAllRecentDetailPages(const RecentDetailState& detail, bool inAddressPopover) {
    auto pages = detail.pages;
    if (pages.empty()) return;
    if (inAddressPopover) {
        closeRecentDetail(true, true);
        InputEvent esc = InputEvent::signal(InputEvent::KeyDown);
        esc.keyCode = KeyCode::Escape;
        bar_.input(esc);
    } else {
        closeRecentDetail(false, true);
    }
    int firstIdx = -1;
    const bool reuseActiveStart = !inAddressPopover && activeTabIsStartPage();
    bool reusedStart = false;
    for (size_t i = 0; i < pages.size(); ++i) {
        const auto& page = pages[i];
        if (page.url.empty()) continue;
        if (page.slotId) {
            const int idx = findTabIndexBySlotId(page.slotId);
            if (idx >= 0 && idx < int(bar_.tabs.size()) && bar_.tabs[idx].address == page.url) {
                if (firstIdx < 0) firstIdx = idx;
                continue;
            }
        }
        if (reuseActiveStart && !reusedStart) {
            reusedStart = true;
            firstIdx = bar_.selected;
            navigateActiveTab(page.url, page.title);
            continue;
        }
        openFavorite(page.url, true);
        if (firstIdx < 0 && !bar_.tabs.empty()) firstIdx = int(bar_.tabs.size()) - 1;
    }
    if (firstIdx >= 0 && firstIdx < int(bar_.tabs.size()) && firstIdx != bar_.selected) selectTab(firstIdx);
}

void SafariumApp::openRecentDetailInTabGroup(const RecentDetailState& detail, int targetGroupIdx, bool inAddressPopover) {
    if (detail.pages.empty() || privateMode_) return;
    if (targetGroupIdx == activeTabGroupIndex()) {
        openAllRecentDetailPages(detail, inAddressPopover);
        return;
    }
    const std::string groupName = detail.title.empty() ? "Tab Group" : detail.title;
    std::vector<TabGroupTab> tabs;
    tabs.reserve(detail.pages.size());
    for (const auto& p : detail.pages) {
        if (!p.url.empty()) tabs.push_back({p.title.empty() ? groupName : p.title, p.url, false});
    }
    if (tabs.empty()) return;
    if (!saveSession()) { reportTabGroupSaveFailure(); return; }
    if (targetGroupIdx < 0) {
        targetGroupIdx = activeTabGroupStore().createGroup(groupName, tabs);
        if (targetGroupIdx < 0) { reportTabGroupSaveFailure(); return; }
    } else if (!addTabsToGroup(targetGroupIdx, tabs, true)) return;
    if (inAddressPopover) {
        closeRecentDetail(true, true);
        InputEvent esc = InputEvent::signal(InputEvent::KeyDown);
        esc.keyCode = KeyCode::Escape;
        bar_.input(esc);
    } else {
        closeRecentDetail(false, true);
    }
    loadTabGroup(targetGroupIdx);
}

void SafariumApp::hideRecentTopic(const std::string& domain, bool inAddressPopover) {
    const auto host = BrowserSettingsStore::normalizeHost(domain);
    if (!host.empty()) {
        if (!privateMode_) {
            auto& hidden = settingsStore_.data().hiddenRecentTopics;
            if (std::find(hidden.begin(), hidden.end(), host) == hidden.end()) {
                hidden.push_back(host);
                settingsStore_.save();
            }
        }
        std::erase_if(recents_, [&](const RecentVisit& v) { return v.domain == host; });
    }
    closeRecentDetail(inAddressPopover, false);
    if (!privateMode_ && !host.empty()) savedPagesChanged();
    wakeDisplay();
}

void SafariumApp::openRecentDetailMoreMenu(const RecentDetailState& detail, Rect moreBtn, bool inAddressPopover) {
    recentPillMenuPages_.clear();
    recentDetailMenuOpen_ = true;
    recentDetailMenuFromAddress_ = inAddressPopover;
    recentDetailMenuDomain_ = detail.domain;
    recentDetailMenuGroupIds_.clear();

    std::vector<ContextMenu::Item> items;
    if (!privateMode_) {
        ContextMenu::Item openGroup{"Open in Tab Group"};
        openGroup.addItem({"New Tab Group", 1000});
        const auto& groups = activeTabGroupStore().groups();
        if (groups.size() > 1) {
            openGroup.addSeparator();
            for (int i = 1; i < int(groups.size()); ++i) {
                recentDetailMenuGroupIds_.push_back(groups[i].id);
                openGroup.addItem({groups[i].name.empty() ? "Untitled" : groups[i].name,
                                   1000 + int(recentDetailMenuGroupIds_.size())});
            }
        }
        items.push_back(std::move(openGroup));
    }
    items.push_back({"Hide Topic", 2000});
    const float menuW = measureContextMenuWidth(startMenu_, items, rendererRef_);
    const float anchorX = clampf(moreBtn.right() - menuW, 12.f, std::max(12.f, vpW_ - menuW - 12.f));
    openWebMenu(startMenu_, std::move(items), {anchorX, moreBtn.bottom() + 4.f}, {vpW_, vpH_},
                darkMode_, rendererRef_, /*atPointer=*/false);
}

void SafariumApp::transformStartOrPanelLayer(DrawList& out, bool overlay, size_t rectStart, size_t imgStart,
                                             size_t textStart, float alpha, float dx, float dy, float scale,
                                             Vec2 origin, Vec4 clip) const {
    const bool identity = std::abs(alpha - 1.f) < 0.0005f && std::abs(dx) < 0.01f &&
                          std::abs(dy) < 0.01f && std::abs(scale - 1.f) < 0.0005f;
    if (identity) return;
    auto xformPt = [&](float x, float y) -> Vec2 {
        return {origin.x + (x - origin.x) * scale + dx, origin.y + (y - origin.y) * scale + dy};
    };
    auto intersectClip = [&](Vec4& c) {
        if (clip.z <= 0.f || clip.w <= 0.f) return;
        if (c.z <= 0.f || c.w <= 0.f) { c = clip; return; }
        const float x0 = std::max(c.x, clip.x), y0 = std::max(c.y, clip.y);
        const float x1 = std::min(c.x + c.z, clip.x + clip.z), y1 = std::min(c.y + c.w, clip.y + clip.w);
        c = (x1 > x0 && y1 > y0) ? Vec4{x0, y0, x1 - x0, y1 - y0} : Vec4{-2.f, -2.f, 1.f, 1.f};
    };
    auto& rects = overlay ? out.uiOverlayRects : out.uiMainRects;
    for (size_t i = rectStart; i < rects.size(); ++i) {
        auto& r = rects[i];
        const Vec2 tl = xformPt(r.x, r.y);
        r.x = tl.x; r.y = tl.y; r.w *= scale; r.h *= scale;
        r.radius *= scale; r.borderWidth *= scale; r.shadowBlur *= scale; r.shadowOffsetY *= scale;
        r.fillColor.w *= alpha; r.borderColor.w *= alpha; r.shadowColor.w *= alpha;
        intersectClip(r.clipRect);
    }
    for (size_t i = imgStart; i < out.images.size(); ++i) {
        auto& img = out.images[i];
        if (overlay != (img.style.layer == ImageLayer::Overlay)) continue;
        const Vec2 tl = xformPt(img.frame.x, img.frame.y);
        img.frame = {tl.x, tl.y, img.frame.w * scale, img.frame.h * scale};
        img.style.radius *= scale;
        img.style.opacity *= alpha;
        intersectClip(img.style.clipRect);
    }
    const int targetTier = overlay ? 2 : 1;
    for (size_t i = textStart; i < out.texts.size(); ++i) {
        auto& t = out.texts[i];
        if (t.tier != targetTier) continue;
        const Vec2 p = xformPt(t.x, t.y);
        t.x = p.x; t.y = p.y;
        t.drawScale *= scale;
        t.color.w *= alpha;
        intersectClip(t.clipRect);
    }
}

void SafariumApp::drawRecentDetailView(const ElementContext& ctx, DrawList& out, Renderer& renderer,
                                       const RecentDetailState& detail, Rect area, Vec4 clip,
                                       bool inAddressPopover, bool dark, float darkMix, float startReveal,
                                       const ThemeColors& tc, float alpha, float dx, float scale,
                                       Vec2 scaleOrigin) {
    if (alpha <= 0.002f) return;
    const int tier = inAddressPopover ? 2 : 1;
    auto& rects = inAddressPopover ? out.uiOverlayRects : out.uiMainRects;
    const size_t rectStart = rects.size();
    const size_t imgStart = out.images.size();
    const size_t textStart = out.texts.size();

    const auto g = computeRecentDetailGeom(area, inAddressPopover, &renderer);
    const Vec4 hdrInk = inAddressPopover
        ? (dark ? Vec4::rgba(1, 1, 1, 0.94f) : Vec4::rgba(0.11f, 0.11f, 0.12f, 0.96f))
        : mixColor(mixColor(Vec4::hex(0x2d2e30), Vec4::rgba(1, 1, 1, 0.95f), darkMix),
                   Vec4::hex(0x2d2e30), startReveal);
    const Vec4 primaryInk = inAddressPopover
        ? (dark ? Vec4::rgba(1, 1, 1, 0.94f) : Vec4::rgba(0.12f, 0.12f, 0.13f, 0.96f))
        : mixColor(mixColor(Vec4::rgba(0.133f, 0.133f, 0.133f, 1.0f), Vec4::rgba(1, 1, 1, 0.94f), darkMix),
                   Vec4::rgba(0.110f, 0.114f, 0.122f, 0.96f), startReveal);
    const Vec4 secondaryInk = inAddressPopover
        ? (dark ? Vec4::rgba(1, 1, 1, 0.58f) : Vec4::rgba(0.38f, 0.39f, 0.42f, 0.90f))
        : mixColor(mixColor(Vec4::rgba(0.42f, 0.43f, 0.46f, 1.0f), Vec4::rgba(1, 1, 1, 0.62f), darkMix),
                   Vec4::rgba(0.24f, 0.25f, 0.27f, 0.84f), startReveal);
    const bool useLightAccent = !inAddressPopover && startWallpaper();
    const Vec4 actionInk = useLightAccent ? Vec4::rgba(1.f, 1.f, 1.f, 0.92f) : tc.accentBlue;

    const bool interactive = detail.open && detail.progress.value > 0.85f && !startMenu_.isOpen();
    const bool backHov = interactive && g.backBtn.contains(mouse_);
    const bool backDown = detail.pressedPart == 1 && g.backBtn.contains(mouse_);
    const Vec4 backBg = dark
        ? Vec4::rgba(1.f, 1.f, 1.f, backDown ? 0.34f : (backHov ? 0.25f : 0.18f))
        : Vec4::rgba(0.20f, 0.20f, 0.22f, backDown ? 0.92f : (backHov ? 0.84f : 0.74f));
    rects.push_back(makeRectCmd(ctx, g.backBtn, g.backBtn.h * 0.5f, backBg, {}, 0, {}, 0, 0, clip));
    putTextCmd(ctx, out, "sf:chevron.left", g.backBtn.center().x - 0.5f, g.backBtn.center().y,
               inAddressPopover ? 11.f : 11.5f, FontWeight::Semibold, Vec4::rgba(1, 1, 1, 0.96f), 1, tier, clip);

    const float titleX = g.backBtn.right() + 10.f;
    const float titleMaxW = std::max(40.f, g.openAllBtn.x - 12.f - titleX);
    const float titlePt = inAddressPopover ? 20.5f : 22.f;
    const std::string titleStr = renderer.fitText(detail.title.empty() ? detail.domain : detail.title,
                                                titleMaxW, titlePt, FontWeight::Bold);
    putTextCmd(ctx, out, titleStr, titleX, g.header.center().y, titlePt, FontWeight::Bold, hdrInk, 0, tier, clip);

    const bool openAllHov = interactive && g.openAllBtn.contains(mouse_);
    const bool openAllDown = detail.pressedPart == 2 && g.openAllBtn.contains(mouse_);
    Vec4 openAllColor = actionInk;
    if (openAllDown) openAllColor.w *= 0.45f;
    else if (openAllHov) openAllColor.w *= 0.78f;
    putTextCmd(ctx, out, "Open All", g.openAllBtn.right() - 6.f, g.header.center().y, 13.5f,
               FontWeight::Medium, openAllColor, 2, tier, clip);

    const bool moreHov = interactive && g.moreBtn.contains(mouse_);
    const bool moreDown = detail.pressedPart == 3 && g.moreBtn.contains(mouse_);
    if (moreHov || moreDown) {
        const Vec4 mBg = dark ? Vec4::rgba(1, 1, 1, moreDown ? 0.18f : 0.10f)
                              : Vec4::rgba(0, 0, 0, moreDown ? 0.10f : 0.05f);
        rects.push_back(makeRectCmd(ctx, g.moreBtn, g.moreBtn.h * 0.5f, mBg, {}, 0, {}, 0, 0, clip));
    }
    Vec4 moreColor = actionInk;
    if (moreDown) moreColor.w *= 0.45f;
    putTextCmd(ctx, out, "sf:ellipsis.circle", g.moreBtn.center().x, g.moreBtn.center().y,
               17.5f, FontWeight::Regular, moreColor, 1, tier, clip);

    const Vec4 cardFill = inAddressPopover
        ? (dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.09f) : Vec4::rgba(1.f, 1.f, 1.f, 0.76f))
        : (dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.11f) : Vec4::rgba(1.f, 1.f, 1.f, 0.78f + (0.32f - 0.78f) * startReveal));
    const Vec4 cardBorder = inAddressPopover
        ? (dark ? Vec4{} : Vec4::rgba(0.f, 0.f, 0.f, 0.05f))
        : (dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.09f) : Vec4::rgba(0.f, 0.f, 0.f, 0.05f));
    const Vec4 hoverOverlay = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.05f) : Vec4::rgba(0.f, 0.f, 0.f, 0.035f);
    const Vec4 pressOverlay = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.12f) : Vec4::rgba(0.f, 0.f, 0.f, 0.085f);

    // Undo the opening/closing scale before finding visible rows. Keep the
    // whole list for scroll bounds, Open All and stable card indices.
    const auto unscaleY = [&](float y) { return scaleOrigin.y + (y - scaleOrigin.y) / scale; };
    const int first = g.rowAt(unscaleY(clip.y)) * g.columns;
    const int end = std::min(int(detail.pages.size()), (g.rowAt(unscaleY(clip.y + clip.w)) + 1) * g.columns);
    for (int i = first; i < end; ++i) {
        const auto& page = detail.pages[i];
        const Rect cr = g.card(i);
        const bool hov = interactive && cr.contains(mouse_);
        const bool down = detail.pressedPart == 4 && detail.pressedIndex == i && cr.contains(mouse_);
        rects.push_back(makeRectCmd(ctx, cr, 18.f, cardFill, cardBorder, 0.5f, {}, 0, 0, clip));
        if (down || hov)
            rects.push_back(makeRectCmd(ctx, cr, 18.f, down ? pressOverlay : hoverOverlay, {}, 0, {}, 0, 0, clip));

        const float pad = 16.f;
        const float icoSz = cr.h - pad * 2.f;
        const Rect icoR{cr.x + pad, cr.y + pad, icoSz, icoSz};
        const std::string host = BrowserSettingsStore::normalizeHost(page.url);
        const std::string& labelSrc = !page.title.empty() ? page.title : (!host.empty() ? host : detail.title);
        std::string mono;
        for (unsigned char ch : labelSrc) {
            if (std::isalnum(ch)) { mono.push_back(static_cast<char>(std::toupper(ch))); break; }
        }
        drawDomainIcon(ctx, out, renderer, host.empty() ? detail.domain : host, mono,
                       detail.brandColor, icoR, 12.f, tier, clip, 1.f, true);

        const float tx = icoR.right() + 14.f;
        const float tw = std::max(24.f, cr.right() - tx - 14.f);
        const std::string pageTitle = page.title.empty() ? (host.empty() ? page.url : host) : page.title;
        putTextCmd(ctx, out, renderer.fitText(pageTitle, tw, 13.f, FontWeight::Semibold),
                   tx, icoR.y + 10.f, 13.f, FontWeight::Semibold, primaryInk, 0, tier, clip);
        putTextCmd(ctx, out, renderer.fitText(host.empty() ? detail.domain : host, tw, 11.5f, FontWeight::Regular),
                   tx, icoR.y + 28.f, 11.5f, FontWeight::Regular, secondaryInk, 0, tier, clip);

        const float footY = icoR.bottom() - 10.f;
        putTextCmd(ctx, out, "sf:clock", tx + 5.5f, footY, 11.f, FontWeight::Regular, secondaryInk, 1, tier, clip);
        putTextCmd(ctx, out, page.timeAgo.empty() ? "Today" : page.timeAgo,
                   tx + 17.f, footY, 11.5f, FontWeight::Regular, secondaryInk, 0, tier, clip);
    }

    transformStartOrPanelLayer(out, inAddressPopover, rectStart, imgStart, textStart,
                               alpha, dx, 0.f, scale, scaleOrigin, clip);
}

bool SafariumApp::handleRecentDetailInput(const InputEvent& ev, RecentDetailState& detail, Rect area,
                                          bool inAddressPopover) {
    using E = InputEvent;
    if (!detail.open) return false;
    if (ev.type == E::Cancel || ev.type == E::FocusLost) {
        detail.cancelPress();
        return false;
    }
    const Vec2 p{ev.x, ev.y};
    const auto g = computeRecentDetailGeom(area, inAddressPopover, rendererRef_);
    auto hitTest = [&]() -> std::pair<int, int> {
        if (g.backBtn.contains(p)) return {1, -1};
        if (g.openAllBtn.contains(p)) return {2, -1};
        if (g.moreBtn.contains(p)) return {3, -1};
        const int first = g.rowAt(p.y) * g.columns;
        const int end = std::min(first + g.columns, int(detail.pages.size()));
        for (int i = first; i < end; ++i) {
            if (g.card(i).contains(p)) return {4, i};
        }
        return {0, -1};
    };

    if (ev.type == E::MouseMove) return detail.pressedPart != 0;
    if (ev.type == E::MouseDown || ev.type == E::MiddleMouseDown) {
        const auto [part, idx] = hitTest();
        if (part == 0) return false;
        if (ev.type == E::MiddleMouseDown && part != 4) return false;
        detail.pressedPart = part;
        detail.pressedIndex = idx;
        detail.pressedMiddle = (ev.type == E::MiddleMouseDown);
        return true;
    }
    if (ev.type == E::MouseUp || ev.type == E::MiddleMouseUp) {
        const int part = std::exchange(detail.pressedPart, 0);
        const int idx = std::exchange(detail.pressedIndex, -1);
        const bool middle = std::exchange(detail.pressedMiddle, false);
        if (part == 0) return false;
        const auto [curPart, curIdx] = hitTest();
        if (part != curPart || idx != curIdx || middle != (ev.type == E::MiddleMouseUp)) return true;
        if (part == 1) {
            closeRecentDetail(inAddressPopover, false);
        } else if (part == 2) {
            openAllRecentDetailPages(detail, inAddressPopover);
        } else if (part == 3) {
            openRecentDetailMoreMenu(detail, g.moreBtn, inAddressPopover);
        } else if (part == 4 && idx >= 0 && idx < int(detail.pages.size())) {
            const auto page = detail.pages[idx];
            if (inAddressPopover) {
                closeRecentDetail(true, true);
                InputEvent esc = InputEvent::signal(InputEvent::KeyDown);
                esc.keyCode = KeyCode::Escape;
                bar_.input(esc);
            } else {
                closeRecentDetail(false, true);
            }
            if (middle || ev.cmd || ev.ctrl) {
                openFavorite(page.url, true);
            } else if (page.slotId) {
                const int tabIdx = findTabIndexBySlotId(page.slotId);
                if (tabIdx >= 0 && tabIdx < int(bar_.tabs.size()) && bar_.tabs[tabIdx].address == page.url) {
                    selectTab(tabIdx);
                    return true;
                }
                navigateActiveTab(page.url, page.title);
            } else {
                navigateActiveTab(page.url, page.title);
            }
        }
        return true;
    }
    return false;
}

bool SafariumApp::showsDefaultBrowserBanner() const {
    return !privateMode_ && !defaultBrowser_ && !settingsStore_.data().dismissedDefaultBrowserBanner;
}

void SafariumApp::refreshDefaultBrowserStatus() {
#if defined(__APPLE__) && !defined(SAFARIUM_HEADLESS_TESTS)
    const bool current = isDefaultBrowser();
    defaultBrowser_ = current;
    if (settingsSheetOpen_) settingsUI_.defaultBrowser = current;
    if (current && settingsStore_.data().dismissedDefaultBrowserBanner) {
        settingsStore_.data().dismissedDefaultBrowserBanner = false;
        settingsStore_.save();
    }
#endif
}

void SafariumApp::dismissDefaultBrowserBanner() {
    settingsStore_.data().dismissedDefaultBrowserBanner = true;
    settingsStore_.save();
    if (profile_) {
        for (auto* w : profile_->browserWindows) {
            if (w) w->wakeDisplay();
        }
    } else {
        wakeDisplay();
    }
}

void SafariumApp::requestSetDefaultBrowserFromStartPage() {
#ifdef __APPLE__
    if (defaultBrowserPending_ || defaultBrowser_) return;
    defaultBrowserPending_ = true;
    std::weak_ptr<BrowserProfile> weakProfile = profile_;
    requestDefaultBrowser([weakProfile](std::string) {
        auto prof = weakProfile.lock();
        if (!prof) return;
        const bool nowDefault = isDefaultBrowser();
        for (auto* w : prof->browserWindows) {
            if (!w) continue;
            w->defaultBrowserPending_ = false;
            w->defaultBrowser_ = nowDefault;
            w->settingsUI_.defaultBrowser = nowDefault;
            w->wakeDisplay();
        }
        if (auto sw = prof->settingsWindow.lock()) {
            sw->settingsUI_.defaultBrowserPending = false;
            sw->settingsUI_.defaultBrowser = nowDefault;
            sw->wakeDisplay();
        }
    });
#endif
}

SafariumApp::StartLayout SafariumApp::startLayout(float offsetY) const {
    StartLayout l{};
    const auto pane = contentBounds();
    l.width = std::max(1.f, std::min(Metrics::kStartColumnW, pane.w - 48));
    l.x = pane.x + (pane.w - l.width) * .5f;
    l.top = pageTop() + Metrics::kStartTopPadding - offsetY;
    const auto& prefs = settingsStore_.data();
    float y = l.top;
    if (privateMode_) {
        // Wrap once per width. Paint, scrolling and the first section all use this height.
        const float width = std::min(l.width, 728.f);
        const float textWidth = std::max(1.f, std::min(600.f, width - 40.f));
        if (rendererRef_ && privateMessageWidth_ != textWidth) {
            privateMessageWidth_ = textWidth;
            privateMessageLines_.clear();
            const std::string body = "Safarium is designed with privacy in mind by preventing tracking by default. Private Browsing adds "
                "additional privacy protections for all tabs in this window. After you close this window, Safarium won’t "
                "remember the pages you visited, your search history, or your AutoFill information.";
            size_t start = 0;
            while (start < body.size()) {
                auto end = body.find(' ', start);
                while (end != std::string::npos) {
                    const auto next = body.find(' ', end + 1);
                    if (rendererRef_->measureTextWidth(body.substr(start, next - start), 13.f, FontWeight::Regular) > textWidth) break;
                    end = next;
                }
                privateMessageLines_.push_back(body.substr(start, end - start));
                if (end == std::string::npos) break;
                start = end + 1;
            }
        }
        const float height = 82.f + 16.f * std::max<size_t>(3, privateMessageLines_.size());
        l.privateBanner = {l.x + (l.width - width) * .5f, y, width, height};
        y += height + 24.f;
    } else if (showsDefaultBrowserBanner()) {
        const float width = std::max(1.f, std::min(824.f, pane.w - 48.f));
        const float ctaW = rendererRef_
            ? std::max(162.f, rendererRef_->measureTextWidth("Set as Default Browser", 13.f, FontWeight::Regular) + 28.f)
            : 164.f;
        const float textWidth = std::max(120.f, width - 88.f - ctaW - 30.f);
        const std::string appName = prefs.effectiveAppName();
        if (defaultBannerLines_.empty() || defaultBannerTextWidth_ != textWidth || defaultBannerAppName_ != appName) {
            defaultBannerTextWidth_ = textWidth;
            defaultBannerAppName_ = appName;
            defaultBannerLines_.clear();
            const std::string boldPrefix = appName + ".";
            const std::string body = "Faster performance, increased privacy protection, and optimized battery life. You can change this later in Settings.";
            if (!rendererRef_) {
                defaultBannerLines_ = {" Faster performance, increased privacy protection, and optimized battery life. You can",
                                       "change this later in Settings."};
            } else {
                const float boldW = rendererRef_->measureTextWidth(boldPrefix, 13.f, FontWeight::Bold);
                size_t start = 0;
                bool firstLine = true;
                while (start < body.size()) {
                    const float avail = firstLine ? std::max(40.f, textWidth - boldW) : textWidth;
                    const std::string lead = firstLine ? " " : "";
                    auto end = body.find(' ', start);
                    while (end != std::string::npos) {
                        const auto next = body.find(' ', end + 1);
                        const std::string candidate = lead + body.substr(start, next - start);
                        if (rendererRef_->measureTextWidth(candidate, 13.f, FontWeight::Regular) > avail) break;
                        end = next;
                    }
                    defaultBannerLines_.push_back(lead + body.substr(start, end - start));
                    firstLine = false;
                    if (end == std::string::npos) break;
                    start = end + 1;
                }
            }
        }
        const float height = std::max(56.f, 22.f + 17.f * std::max<size_t>(2, defaultBannerLines_.size()));
        const Rect b{pane.x + (pane.w - width) * .5f, y, width, height};
        l.defaultBrowserBanner = b;
        l.defaultBrowserClose = {b.x + 12.f, b.center().y - 12.f, 24.f, 24.f};
        l.defaultBrowserBtn = {b.right() - 14.f - ctaW, b.center().y - 14.f, ctaW, 28.f};
        y += height + 24.f;
    }
    // Drawing, hit testing and scroll limits share the same section positions,
    // including empty sections and the in-between frames of Favorites expansion.
    for (auto section : prefs.startPageOrder) {
        switch (section) {
        case start_page::Favorites: {
            l.favoritesY = y;
            if (!prefs.showFavoritesInStartPage) break;
            if (favorites_.empty() && startFavoriteExits_.empty()) {
                y += 132.f;
                break;
            }
            const int expanded = int(favorites_.size());
            const int collapsed = std::min(16, expanded);
            l.count = startShowAll_ || startPress_.dragging ? expanded : collapsed;
            const float progress = startFavoritesExpansion_.initialized ? startFavoritesExpansion_.value : 0;
            int layoutCount = expanded;
            for (const auto& exit : startFavoriteExits_) layoutCount = std::max(layoutCount, exit.previousCount);
            l.favoritesBottom = lerpf(l.tile(std::min(16, layoutCount) - 1).bottom(),
                                      l.tile(layoutCount - 1).bottom(), progress);
            y = l.favoritesBottom + 24;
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

void SafariumApp::removeFavorite(int index, const std::string& url, bool panel) {
    if (index < 0 || index >= int(favorites_.size()) || favorites_[index].url != url ||
        !bookmarksStore_.deleteFavorite(index, url, favoritesFolder_)) return;

    // Commit immediately. Only the artwork lingers, outside the live hit targets.
    auto& grid = panel ? addressTileMotion_ : tileMotion_;
    auto& exits = panel ? addressFavoriteExits_ : startFavoriteExits_;
    if (!prefersReducedMotion() && index < int(grid.size())) {
        auto& exit = exits.emplace_back(FavoriteExit{favorites_[index], grid[index], favoriteJiggle_.pose(index),
                                                    index, int(favorites_.size())});
        exit.opacity.animateTo(0.f, {.18f, Animation::easeInOut()});
        // Keep each survivor at its presented position and target its predecessor's slot.
        for (size_t i = grid.size() - 1; i > size_t(index); --i) {
            auto& tile = grid[i];
            const auto& previous = grid[i - 1];
            if (previous.x.initialized) tile.x.animateTo(previous.x.target, .22f);
            if (previous.y.initialized) tile.y.animateTo(previous.y.target, .22f);
        }
        grid.erase(grid.begin() + index);
    } else grid.clear();
    (panel ? tileMotion_ : addressTileMotion_).clear();
    savedPagesChanged();
    wakeDisplay();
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
    if (startRecentDetail_.open) {
        if (ev.type == E::MouseMove && startRecentDetail_.pressedPart == 0) return false;
        if (ev.type != E::MouseDown && ev.type != E::MouseUp && ev.type != E::MiddleMouseDown &&
            ev.type != E::MiddleMouseUp && ev.type != E::MouseMove && ev.type != E::Cancel && ev.type != E::FocusLost)
            return false;
        if (!webBounds().contains(point) && startRecentDetail_.pressedPart == 0) return false;
        refreshRecentDetailPages(startRecentDetail_);
        const auto cb = contentBounds();
        const float colW = std::max(1.f, std::min(Metrics::kStartColumnW, cb.w - 48.f));
        const float colX = cb.x + (cb.w - colW) * 0.5f;
        const float contentH = startRecentDetailContentHeight(colW);
        const float availH = std::max(1.f, vpH_ - pageTop() - 48.f);
        const float topY = (contentH < availH
            ? pageTop() + std::max(Metrics::kStartTopPadding, (availH - contentH) * 0.42f)
            : pageTop() + Metrics::kStartTopPadding) - startPageVisualScrollY();
        return handleRecentDetailInput(ev, startRecentDetail_, {colX, topY, colW, contentH}, false);
    }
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
    if (p.source == -5) {
        if (ev.type == E::MouseUp) {
            p = {};
            if (inside && l.defaultBrowserClose.contains(point)) dismissDefaultBrowserBanner();
        }
        return true;
    }
    if (p.source == -6) {
        if (ev.type == E::MouseUp) {
            p = {};
            if (inside && l.defaultBrowserBtn.contains(point)) requestSetDefaultBrowserFromStartPage();
        }
        return true;
    }
    auto cell = [&](int i) {
        const auto slot = l.tile(i);
        if (i >= int(tileMotion_.size())) return slot;
        return tileMotion_[i].presented(slot, {l.x, l.favoritesY}, {l.width / Metrics::kStartColumnW, 1});
    };
    auto badge = [&](int i) {
        auto tile = cell(i);
        const float size = Metrics::kFavIconSize * l.width / Metrics::kStartColumnW;
        return inside && favoriteJiggle_.hit(i, {tile.center().x - size / 2, tile.y + 4, size, size}, point);
    };
    auto favoriteAtPoint = [&](bool includeBadges) {
        if (!inside || point.y > l.favoritesBottom) return -1;
        return hitFavorite(tileMotion_, l.count, [&](int i) {
            return cell(i).contains(point) || (includeBadges && badge(i));
        });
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
                if (bookmarksStore_.moveFavorite(index, press.target, press.url, favoritesFolder_)) {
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
                if (inside && l.recent && cardR.contains(point) && (!press.pill || pill.contains(point))) {
                    if (press.middle || ev.cmd || ev.ctrl) openFavorite(press.url, true);
                    else openRecentDetail(visit, false);
                }
            } else if (favoriteAtPoint(press.badge) != index) {
                return true;
            } else if (press.badge) {
                if (badge(index)) removeFavorite(index, press.url, false);
            } else {
                openFavorite(press.url, press.middle || ev.cmd || ev.ctrl);
            }
            return true;
        }
    }
    if (!inside || (ev.type != E::MouseDown && ev.type != E::MiddleMouseDown && ev.type != E::ContextMenu))
        return false;
    if (ev.type == E::MouseDown && l.defaultBrowserBanner.w > 0 && l.defaultBrowserBanner.contains(point)) {
        p = {};
        if (l.defaultBrowserClose.contains(point)) p.source = -5;
        else if (!defaultBrowserPending_ && l.defaultBrowserBtn.contains(point)) p.source = -6;
        return true;
    }
    if (const int i = favoriteAtPoint(ev.type == E::MouseDown); i >= 0) {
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
        p.badge = ev.type == E::MouseDown && badge(i);
        p.down = point;
        const auto tile = cell(i);
        p.grab = {point.x - tile.x, point.y - tile.y};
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
    if (settingsStore_.data().showFavoritesInStartPage && favorites_.empty() && startFavoriteExits_.empty()) {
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
        if (recentDetailMenuOpen_) {
            const bool fromAddress = recentDetailMenuFromAddress_;
            auto& detail = fromAddress ? addressRecentDetail_ : startRecentDetail_;
            if (action == 1000) {
                openRecentDetailInTabGroup(detail, -1, fromAddress);
            } else if (action >= 1001 && action < 1001 + int(recentDetailMenuGroupIds_.size())) {
                const int group = activeTabGroupStore().indexForId(recentDetailMenuGroupIds_[action - 1001]);
                if (group > 0) openRecentDetailInTabGroup(detail, group, fromAddress);
            } else if (action == 2000) {
                hideRecentTopic(recentDetailMenuDomain_, fromAddress);
            }
            if (!startMenu_.isOpen()) {
                recentDetailMenuOpen_ = false;
                recentDetailMenuGroupIds_.clear();
                recentDetailMenuDomain_.clear();
            }
            return true;
        }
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
            auto child = std::make_shared<SafariumApp>(privateMode_, profile_, activeProfileId_);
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
        case 6: removeFavorite(menuIndex_, menuUrl_, false); break;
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
            if (bookmarksStore_.editFavorite(menuIndex_, menuUrl_, editingAddress_ ? "" : text, url, favoritesFolder_))
                savedPagesChanged();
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
    if (favorites_.empty() && startFavoriteExits_.empty()) {
        const auto* activeProf = (!privateMode_ && profile_ && profile_->profiles.isEnabled())
            ? profile_->profiles.activeOrDefault(activeProfileId_) : nullptr;
        std::string prompt = "Drag here to add to Favorites.";
        if (activeProf && !activeProf->isPersonal() && !activeProf->name.empty()) {
            const std::string prefix = "Drag here to add to “", suffix = "” Favorites.";
            const float available = l.width - renderer.measureTextWidth(prefix + suffix, 16.f, FontWeight::Semibold);
            prompt = prefix + renderer.fitText(activeProf->name, available, 16.f, FontWeight::Semibold) + suffix;
        }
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
    auto drawTile = [&](int i, FavoriteExit* exit = nullptr) {
        const float alpha = i < 16 ? 1.f : expansion;
        if (alpha <= .001f) return;
        int slot = i;
        if (dragged >= 0) {
            if (i > dragged && i <= press.target) --slot;
            if (i < dragged && i >= press.target) ++slot;
        }
        auto cell = l.tile(slot);
        auto& motion = exit ? exit->motion : tileMotion_[i];
        auto place = [&](TimedFloat& axis, float target, float grab) {
            if (exit) return axis.value;
            if (i == dragged || ctx.reducedMotion) axis.snap(i == dragged ? grab : target);
            else if (!axis.initialized || std::abs(axis.target - target) > .01f) axis.animateTo(target, .22f);
            return axis.value;
        };
        // Animate reordering in the grid's own coordinates. During a sidebar
        // slide the pane already animates the pitch, icon size and hit boxes.
        const float scale = l.width / Metrics::kStartColumnW;
        cell.x = l.x + scale * place(motion.x, (cell.x - l.x) / scale, (mouse_.x - press.grab.x - l.x) / scale);
        cell.y = l.favoritesY + place(motion.y, cell.y - l.favoritesY, mouse_.y - press.grab.y - l.favoritesY);
        const float liftTarget = (i == dragged) ? 1.0f : 0.0f;
        if (!motion.lift.initialized) motion.lift.snap(liftTarget);
        else if (std::abs(motion.lift.target - liftTarget) > 0.001f)
            motion.lift.animateTo(liftTarget, i == dragged ? 0.18f : 0.22f);
        const float lift = motion.lift.value;
        // Keep fading rows inside the animated grid. A lifted tile can still
        // follow the pointer beyond it and return without losing its shadow.
        const bool elevated = (!exit && i == dragged) || motion.raised();
        const float topClipY = elevated ? std::max(clip.y, pageTop()) : clip.y;
        const float bottom = elevated ? clip.y + clip.w : std::min(clip.y + clip.w, l.favoritesBottom + 6.f);
        if (bottom <= topClipY || cell.bottom() + 28.f < topClipY || cell.y - 20.f > bottom) return;
        const Vec4 effClip{clip.x, topClipY, clip.z, bottom - topClipY};
        const float size = Metrics::kFavIconSize * scale;
        Rect icon{cell.center().x - size * .5f, cell.y + 4, size, size};
        const float radius = size * 0.33f;
        const auto& f = exit ? exit->site : favorites_[i];
        const ScopedPopoverTransform fade(out, exit ? exit->transform(icon.center()) : PopoverTransform{});
        int layer = elevated ? 2 : 1;
        auto& rects = elevated ? out.uiOverlayRects : out.uiMainRects;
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
        const auto pose = exit ? exit->pose : i == dragged ? FavoritePose{} : favoriteJiggle_.pose(i);
        Rect visual = icon;
        visual.x += pose.offset.x;
        visual.y += pose.offset.y;
        drawDomainIcon(ctx, out, renderer, f.domain, f.monogram, f.brandColor, visual, radius, layer, effClip, alpha, true, pose.angle);
        if (!exit && i == press.source && !press.recent && !press.closedTab && !press.reading && !press.suggestion && !press.middle && !press.dragging && !press.badge && cell.contains(mouse_))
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
        return i < int(tileMotion_.size()) && tileMotion_[i].raised();
    };
    for (auto& exit : startFavoriteExits_) drawTile(exit.index, &exit);
    for (int i = 0; i < drawCount; ++i) if (i != dragged && !isSettling(i)) drawTile(i);
    for (int i = 0; i < drawCount; ++i) if (i != dragged && isSettling(i)) drawTile(i);
    if (dragged >= 0 && dragged < drawCount) drawTile(dragged);
}

} // namespace safarium
