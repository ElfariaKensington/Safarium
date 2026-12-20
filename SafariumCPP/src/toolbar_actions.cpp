#include "safarium_app.hpp"
#include <algorithm>
#include <cmath>
#include <cctype>

namespace safarium {
using namespace lg;

ExtensionToolbarLayout& SafariumApp::extensionLayout() {
    auto& settings = settingsStore_.data();
    return privateMode_ ? settings.privateExtensionToolbar : settings.extensionToolbar;
}

void SafariumApp::setupCustomization() {
    bar_.customization = privateMode_ ? &profile_->privateToolbar : &profile_->toolbar;
    bar_.onCustomAction = [this](ToolbarItem item) { toolbarAction(item); };
    bar_.privacyPopoverOpen = [this] { return privacyPopoverOpen_; };
    configureGlassCapsuleButton(privacyReportButton_, "Privacy Report…", false, 26.f);
    configureGlassCapsuleButton(privacyWebsiteButton_, "Website Settings…", false, 26.f);
    privacyReportButton_.config.onClick = [this] {
        privacyPopoverOpen_ = false;
        setPrivacySheetOpen(true);
    };
    privacyWebsiteButton_.config.onClick = [this] {
        privacyPopoverOpen_ = false;
        setWebsiteSettingsOpen(true);
    };
    customizeSheet_.extensions = [this] {
        std::vector<CustomizeSheet::Extension> items;
        for (auto& ext : extensionStore_.extensions()) {
            if (!ext.enabled || (privateMode_ && !ext.allowInPrivate)) continue;
            auto it = images_.find("ext_ico:" + ext.id);
            const auto& hidden = extensionLayout().hidden;
            items.push_back({ext.id, ext.name, it == images_.end() ? Image{} : it->second,
                             std::find(hidden.begin(), hidden.end(), ext.id) == hidden.end()});
        }
        return items;
    };
    auto persist = [this] {
        settingsStore_.save();
        ++profile_->extensionsRevision;
        refreshExtensionButtons();
    };
    customizeSheet_.extensionAt = [this](Vec2 point) -> std::optional<std::string> {
        auto* ext = toolbarExtensionForSlot(bar_.extensions.hit(point));
        return ext ? std::optional<std::string>(ext->id) : std::nullopt;
    };
    customizeSheet_.setExtensionVisible = [this, persist](const std::string& id, bool visible) {
        auto& hidden = extensionLayout().hidden;
        std::erase(hidden, id);
        if (!visible) hidden.push_back(id);
        persist();
    };
    customizeSheet_.placeExtension = [this, persist](const std::string& id, Vec2 point) {
        auto& layout = extensionLayout();
        std::erase(layout.hidden, id);
        layout.order.clear();
        bool inserted = false;
        for (int i = 0; i < int(toolbarExtIDs_.size()); ++i) {
            if (toolbarExtIDs_[i] == id) continue;
            if (!inserted && point.x < bar_.extensions.cell(i).center().x) {
                layout.order.push_back(id);
                inserted = true;
            }
            layout.order.push_back(toolbarExtIDs_[i]);
        }
        if (!inserted) layout.order.push_back(id);
        persist();
    };
    customizeSheet_.resetExtensions = [this, persist] { extensionLayout() = {}; persist(); };
}

void SafariumApp::printActivePage() {
    if (!activeTabIsStartPage() && !activeTabIsHistoryPage() && bar_.selected >= 0 && bar_.selected < int(webTabs_.size())) {
        auto& slot = webTabs_[bar_.selected];
        if (slot.tab && !slot.failure.error()) slot.tab->printPage();
    }
}

void SafariumApp::stepZoom(bool zoomIn) {
    if (activeTabIsStartPage() || activeTabIsHistoryPage()) return;
    int next = zoomIn ? 300 : 50;
    for (int level : Metrics::kPageZoomLevels) {
        if (zoomIn && level > zoomPercent_ + 1) { next = level; break; }
        if (!zoomIn && level < zoomPercent_ - 1) next = level;
    }
    applyZoomToActiveTab(next);
}

void SafariumApp::toolbarAction(ToolbarItem item) {
    using T = ToolbarItem;
    switch (item) {
    case T::startPage: navigateActiveTab(""); break;
    case T::home: navigateActiveTab(settingsStore_.data().homepage); break;
    case T::history: if (!sidebarOpen_) setSidebarOpen(true); break;
    case T::bookmarks: bookmarkCurrentPage(); break;
    case T::zoom:
        if (!activeTabIsStartPage() && !activeTabIsHistoryPage()) {
            if (std::abs(zoomPercent_ - 100) > 5) applyZoomToActiveTab(100);
            else stepZoom(true);
        }
        break;
    case T::reload: reloadTabs(); break;
    case T::settings: settingsTab_ = 0; setSettingsSheetOpen(true); break;
    case T::print: printActivePage(); break;
    case T::webInspector: openDevToolsForActiveTab(); break;
    case T::privacyReport:
        if (privacyPopoverOpen_) { privacyPopoverOpen_ = false; break; }
        dismissPopovers();
        {
            const Rect btn = bar_.actionButtonFrame(T::privacyReport);
            privacyAnchor_ = btn.w > 0 ? Vec2{btn.center().x, btn.bottom() + 2.f}
                                       : Vec2{mouse_.x, 46.f};
        }
        privacyScroll_ = 0;
        privacyReportButton_.blur();
        privacyWebsiteButton_.blur();
        privacyReportButton_.frame = {};
        privacyWebsiteButton_.frame = {};
        protectionSwitch_.frame = {};
        privacyPopupHit_ = {};
        privacyPopoverOpen_ = true;
        if (privacyPopoverAnim_.value <= .02f) privacyPopoverAnim_.snap(.03f);
        break;
    default: break;
    }
}

bool SafariumApp::privacyPopoverInput(const InputEvent& ev) {
    using E = InputEvent;
    if (ev.type == InputEvent::FocusLost || ev.type == InputEvent::Cancel ||
        (ev.type == InputEvent::KeyDown && ev.keyCode == KeyCode::Escape)) {
        privacyPopoverOpen_ = false;
        privacyReportButton_.blur();
        privacyWebsiteButton_.blur();
        protectionSwitch_.input(InputEvent::signal(E::Cancel));
        return ev.type == InputEvent::KeyDown;
    }
    InputEvent localEv = ev;
    if (privacyPopup_.w > 0 && privacyPopoverAnim_.value > 0.2f) {
        const float minX = privacyPopup_.x + std::min(26.f, privacyPopup_.w * 0.5f);
        const float maxX = privacyPopup_.right() - std::min(26.f, privacyPopup_.w * 0.5f);
        const Vec2 origin{clampf(privacyAnchor_.x, minX, maxX), privacyAnchor_.y};
        const auto xf = makePopoverTransform(origin, clampf(privacyPopoverAnim_.value, 0.f, 1.1f), 0.f);
        if (xf.scale > 0.2f) {
            const Vec2 local = xf.anchor + (Vec2{ev.x, ev.y} - xf.anchor) * (1.f / xf.scale);
            localEv.x = local.x;
            localEv.y = local.y;
        }
    }
    if (ev.type == InputEvent::Scroll && privacyTrackerList_.contains({localEv.x, localEv.y})) {
        privacyScroll_ -= ev.dy * (ev.precise ? 1.f : 40.f);
        return true;
    }
    if (protectionSwitch_.frame.w > 0 && protectionSwitch_.input(localEv)) return true;
    if (privacyReportButton_.input(localEv) || privacyWebsiteButton_.input(localEv)) return true;
    if ((ev.type == E::MouseDown || ev.type == E::MiddleMouseDown || ev.type == E::ContextMenu) &&
        !privacyPopupHit_.contains({ev.x, ev.y})) {
        privacyPopoverOpen_ = false;
        privacyReportButton_.blur();
        privacyWebsiteButton_.blur();
    }
    return true;
}

void SafariumApp::drawPrivacyPopover(const ElementContext& c, DrawList& out, const ThemeColors& tc) {
    if (bar_.selected < 0 || bar_.selected >= int(bar_.tabs.size())) return;
    const float progress = clampf(privacyPopoverAnim_.value, 0.f, 1.1f);
    if (progress <= 0.02f) return;
    if (const Rect btn = bar_.actionButtonFrame(ToolbarItem::privacyReport); btn.w > 0)
        privacyAnchor_ = {btn.center().x, btn.bottom() + 2.f};
    const auto& tab = bar_.tabs[bar_.selected];
    const bool web = tab.isWebPage();
    const auto host = web ? BrowserSettingsStore::normalizeHost(tab.address) : std::string{};
    const auto& sd = settingsStore_.data();
    const bool enabled = sd.preventCrossSiteTracking && (!web || settingsStore_.siteSettingsForHost(host).contentBlockers);
    PagePrivacy stats;
    bool certificateError = false;
    if (web && bar_.selected < int(webTabs_.size())) {
        auto& slot = webTabs_[bar_.selected];
        if (slot.tab && enabled) stats = slot.tab->pagePrivacy();
        stats.upgraded |= slot.navigationPrivacy.upgraded;
        stats.stripped += slot.navigationPrivacy.stripped;
        if (auto& error = slot.failure.error()) certificateError = error->errorCode <= -200 && error->errorCode >= -217;
    }
    const bool http = tab.address.starts_with("http://");
    const bool chips = enabled && (stats.upgraded || stats.stripped);
    const float rows = enabled ? stats.trackers.size() * 40.f : 0;
    const float listH = std::min(176.f, rows);
    const float h = 190 + (web ? 36 : 0) + (privateMode_ ? 4 : 0) + (chips ? 28 : 0) + listH;
    privacyPopup_ = {clampf(privacyAnchor_.x - 168.f, 10.f, std::max(10.f, vpW_ - 346.f)),
                     privacyAnchor_.y + 11.f, 336.f, h};
    const auto b = privacyPopup_;
    auto xf = drawFloatingPopover(c, out, b, privacyAnchor_, progress);
    privacyPopupHit_ = xf.rect(b);
    const ScopedPopoverTransform content(out, xf, b);
    auto label = [&](const std::string& text, float x, float y, float size, FontWeight weight, Vec4 ink, Vec4 clip = {}) {
        putTextCmd(c, out, text, b.x + x, b.y + y, size, weight, ink, 0, 2, clip);
    };
    auto fill = [&](Rect r, float radius, Vec4 color, Vec4 clip = {}) {
        out.uiOverlayRects.push_back(makeRectCmd(c, r, radius, color, {}, 0, {}, 0, 0, clip));
    };
    const auto green = Vec4::hex(0x34c759);
    const auto symbol = certificateError ? "sf:exclamationmark.shield.fill" : http ? "sf:exclamationmark.triangle.fill" :
                        enabled ? "sf:shield.lefthalf.filled" : "sf:shield.slash.fill";
    const auto tint = certificateError ? Vec4::hex(0xff3b30) : http ? Vec4::hex(0xff9500) : enabled ? green : tc.textSecondary;
    putTextCmd(c, out, symbol, b.x + 29, b.y + 31, 22, FontWeight::Semibold, tint, 1, 2);
    const Vec4 hostClip{b.x + 52, b.y + 10, 268, 44};
    label(host.empty() ? (privateMode_ ? "Private Window" : "Start Page") : host, 52, 23, 14, FontWeight::Semibold, tc.textPrimary, hostClip);
    label(!web ? "Safarium Page" : certificateError ? "Certificate Warning" : http ? "Not Secure (HTTP)" :
          stats.upgraded ? "Automatically Upgraded to HTTPS" : "Connection is Secure (HTTPS)",
          52, 40, 11.5f, FontWeight::Regular, tc.textSecondary, hostClip);
    float y = 58;
    if (privateMode_) {
        fill({b.x + 16, b.y + y, 304, 24}, 7, tc.borderedIdle);
        label("Private Browsing — Never Logged", 26, y + 12, 12, FontWeight::Medium, tc.textPrimary);
        y += 34;
    }
    protectionSwitch_.frame = {};
    if (web) {
        label("Privacy Protections", 16, y + 13, 13, FontWeight::Medium, tc.textPrimary);
        protectionSwitch_.frame = {b.right() - 60, b.y + y + 3, 44, 20};
        protectionSwitch_.config.trackWidth = 44;
        protectionSwitch_.config.trackHeight = 20;
        protectionSwitch_.config.knobWidth = 24;
        protectionSwitch_.config.knobHeight = 16;
        protectionSwitch_.config.onTrackColor = tc.accentBlue;
        if (!protectionSwitch_.state().pressed) protectionSwitch_.setValue(enabled);
        protectionSwitch_.continuous = false;
        protectionSwitch_.onCommit = [this](bool active) {
            if (bar_.selected < 0 || bar_.selected >= int(bar_.tabs.size())) return;
            const auto host = BrowserSettingsStore::normalizeHost(bar_.tabs[bar_.selected].address);
            if (host.empty() || !bar_.tabs[bar_.selected].isWebPage()) return;
            auto site = settingsStore_.siteSettingsForHost(host);
            site.contentBlockers = active;
            settingsStore_.setSiteSettingsForHost(host, site);
            WebEngine::shared().applySettings(settingsStore_.data());
            if (bar_.selected < int(webTabs_.size()) && webTabs_[bar_.selected].tab)
                webTabs_[bar_.selected].tab->reload();
            privacyScroll_ = 0;
        };
        DrawList control;
        protectionSwitch_.draw(c, control);
        for (auto& part : control.uiMainRects) out.uiOverlayRects.push_back(part);
        for (auto& part : control.uiOverlayRects) out.uiOverlayRects.push_back(part);
        for (auto& part : control.glassMain) out.glassOverlay.push_back(part);
        for (auto& part : control.glassOverlay) out.glassOverlay.push_back(part);
        for (auto& part : control.glassTopLens) out.glassTopLens.push_back(part);
        y += 36;
    }
    fill({b.x + 16, b.y + y, 304, 1}, 0, tc.separator);
    std::string summary = "No known trackers found on this webpage";
    if (!enabled) summary = "Protections paused for this website";
    else if (stats.blocked) summary = std::to_string(stats.blocked) +
        (stats.blocked == 1 ? " tracker" : " trackers") + " prevented from profiling you";
    label(summary, 16, y + 20, 13, FontWeight::Semibold, tc.textPrimary);
    y += 38;
    if (chips) {
        float dx = 16;
        if (stats.stripped) {
            const auto teal = Vec4::hex(0x30b0c7);
            fill({b.x + dx, b.y + y + 1, 74, 18}, 9, Vec4::rgba(teal.x, teal.y, teal.z, .17f));
            label(std::to_string(stats.stripped) + " links", dx + 8, y + 10, 11, FontWeight::Semibold, teal);
            dx += 80;
        }
        if (stats.upgraded) {
            fill({b.x + dx, b.y + y + 1, 54, 18}, 9, Vec4::rgba(green.x, green.y, green.z, .17f));
            label("HTTPS", dx + 8, y + 10, 11, FontWeight::Semibold, green);
        }
        y += 28;
    }
    privacyTrackerList_ = {b.x + 16, b.y + y, 304, listH};
    privacyScroll_ = clampf(privacyScroll_, 0, std::max(0.f, rows - listH));
    std::sort(stats.trackers.begin(), stats.trackers.end(), [](auto& a, auto& b) {
        return a.count == b.count ? a.entity < b.entity : a.count > b.count;
    });
    const Vec4 clip{b.x + 16, b.y + y, 304, listH};
    float top = b.y + y - privacyScroll_;
    for (const auto& t : stats.trackers) {
        if (top >= b.y + y + listH) break;
        if (top + 36 > b.y + y) {
            fill({b.x + 16, top, 304, 36}, 8, Vec4::rgba(tc.textPrimary.x, tc.textPrimary.y, tc.textPrimary.z, .05f), clip);
            Vec4 shortClip = clip;
            shortClip.z = 178;
            putTextCmd(c, out, t.entity, b.x + 24, top + 11, 12, FontWeight::Semibold, tc.textPrimary, 0, 2, shortClip);
            putTextCmd(c, out, t.owner, b.x + 24, top + 26, 10.5f, FontWeight::Regular, tc.textSecondary, 0, 2, shortClip);
            auto category = t.category;
            std::transform(category.begin(), category.end(), category.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
            Vec4 color = category.find("fingerprint") != std::string::npos ? Vec4::hex(0xbf35dc) :
                         category.find("advertis") != std::string::npos ? Vec4::hex(0xff9500) :
                         category.find("cookie") != std::string::npos ? Vec4::hex(0xffc92a) : tc.accentBlue;
            Rect pill{b.right() - 134, top + 9, 88, 18};
            fill(pill, 9, Vec4::rgba(color.x, color.y, color.z, .14f), clip);
            putTextCmd(c, out, t.category, pill.center().x, pill.center().y, 10.5f, FontWeight::Semibold, color, 1, 2, clip);
            putTextCmd(c, out, std::to_string(t.count), b.right() - 24, top + 18, 11.5f, FontWeight::Semibold, tc.textSecondary, 2, 2, clip);
        }
        top += 40;
    }
    if (!privateMode_) {
        const auto report = privacyEngine_.snapshot();
        const auto& ps = *report;
        fill({b.x + 16, b.bottom() - 84, 304, 1}, 0, tc.separator);
        std::string total = "30-Day Total: " + std::to_string(ps.trackersPrevented) + " trackers prevented across " +
              std::to_string(ps.websitesPercent) + "% of sites";
        size_t split = total.size();
        if (rendererRef_) while (split && rendererRef_->measureTextWidth(total.substr(0, split), 11.5f, FontWeight::Regular) > 304) {
            const auto word = total.rfind(' ', split - 1);
            if (word == std::string::npos) break;
            split = word;
        }
        label(total.substr(0, split), 16, h - 67, 11.5f, FontWeight::Regular, tc.textSecondary);
        if (split < total.size()) label(total.substr(split + 1), 16, h - 53, 11.5f, FontWeight::Regular, tc.textSecondary);
    }
    privacyReportButton_.frame = {b.x + 16, b.bottom() - 40, 148, 26};
    privacyWebsiteButton_.frame = {b.x + 172, b.bottom() - 40, 148, 26};
    privacyWebsiteButton_.setEnabled(web);
    privacyReportButton_.config.labelColor = tc.textPrimary;
    privacyWebsiteButton_.config.labelColor = web ? tc.textPrimary : tc.textDisabled;
    privacyReportButton_.draw(c, out);
    privacyWebsiteButton_.draw(c, out);
}

} // namespace safarium
