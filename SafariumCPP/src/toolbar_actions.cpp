#include "safarium_app.hpp"
#include "toolbar_menu_style.hpp"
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
    bar_.privacyShieldTint = [this]() -> std::optional<Vec4> {
        const int index = bar_.selected;
        if (index < 0 || index >= int(bar_.tabs.size())) return {};
        const auto& tab = bar_.tabs[index];
        if (!tab.isWebPage() || index >= int(webTabs_.size())) return {};
        const auto& slot = webTabs_[index];
        if (auto& error = slot.failure.error()) {
            if (error->errorCode <= -200 && error->errorCode >= -217) return Vec4::hex(0xff3b30);
            return {};
        }
        if (tab.address.starts_with("http://")) return Vec4::hex(0xff9500);
        if (!slot.tab) return {};
        if (!settingsStore_.data().preventCrossSiteTracking ||
            !settingsStore_.siteSettingsForHost(BrowserSettingsStore::normalizeHost(tab.address)).contentBlockers)
            return Vec4::hex(0x888888);
        return Vec4::hex(0x33c759);
    };
    bar_.privacyShieldToolTip = [this]() -> std::string {
        const int index = bar_.selected;
        if (index < 0 || index >= int(bar_.tabs.size())) return "Privacy Report";
        const auto& tab = bar_.tabs[index];
        if (!tab.isWebPage() || index >= int(webTabs_.size())) return "Privacy Report";
        const auto& slot = webTabs_[index];
        if (auto& error = slot.failure.error()) {
            if (error->errorCode <= -200 && error->errorCode >= -217)
                return "Certificate Warning — Click to view Privacy Report";
        }
        if (tab.address.starts_with("http://"))
            return "Not Secure (HTTP) — Click to view Privacy Report";
        const auto host = BrowserSettingsStore::normalizeHost(tab.address);
        if (!settingsStore_.data().preventCrossSiteTracking ||
            !settingsStore_.siteSettingsForHost(host).contentBlockers)
            return "Privacy Protections Off — Click to view Privacy Report";
        int blocked = slot.tab ? slot.tab->pagePrivacy().blocked : slot.navigationPrivacy.blocked;
        if (blocked > 0)
            return std::to_string(blocked) + (blocked == 1 ? " tracker" : " trackers") +
                   " prevented — Click to view Privacy Report";
        return "Privacy Report";
    };
    configureGlassCapsuleButton(privacyReportButton_, "Privacy Report…", false, 30.f);
    configureGlassCapsuleButton(privacyWebsiteButton_, "Website Settings…", false, 30.f);
    privacyReportButton_.config.fontSize = 13.f;
    privacyReportButton_.config.fontWeight = FontWeight::Regular;
    privacyWebsiteButton_.config.fontSize = 13.f;
    privacyWebsiteButton_.config.fontWeight = FontWeight::Regular;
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
        // A layout change does not change the installed extension registry.
        // Keep popovers and in-progress drags in the other mode untouched.
        layoutExtensionButtons(extensionLayout());
        for (auto* window : profile_->browserWindows) {
            if (window == this || window->privateMode_ != privateMode_) continue;
            window->setExtensionPopoverIdx(-1);
            window->layoutExtensionButtons(extensionLayout());
        }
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
    customizeSheet_.dragNative = [this](std::optional<ToolbarItem> item, std::optional<Vec2> destination) {
        bar_.draggedItem = item;
        bar_.dragDestination = destination;
    };
    // Logical slots may interleave several visual groups. Only compare centers
    // in the destination group, keeping the other groups in their own order.
    auto placement = [this](const std::string& id, Vec2 point) {
        auto layout = extensionLayout();
        std::erase(layout.hidden, id);
        auto& zone = layout.zones[id];
        auto current = std::find(toolbarExtIDs_.begin(), toolbarExtIDs_.end(), id);
        if (current != toolbarExtIDs_.end()) zone = bar_.extensionZones[current - toolbarExtIDs_.begin()];
        zone = bar_.extensionDropZone(point.x, zone);
        layout.order.clear();
        bool inserted = false;
        for (int i = 0; i < int(toolbarExtIDs_.size()); ++i) {
            if (toolbarExtIDs_[i] == id) continue;
            if (!inserted && bar_.extensionZones[i] == zone && point.x < bar_.extensions.cell(i).center().x) {
                layout.order.push_back(id);
                inserted = true;
            }
            layout.order.push_back(toolbarExtIDs_[i]);
        }
        if (!inserted) layout.order.push_back(id);
        return layout;
    };
    customizeSheet_.previewExtensionDrop = [this, placement](const std::string& id, std::optional<Vec2> point) {
        auto preview = point ? placement(id, *point) : extensionLayout();
        if (!point) preview.hidden.push_back(id);
        layoutExtensionButtons(preview, id);
    };
    customizeSheet_.endExtensionPreview = [this](const std::string& id, Vec2 from) {
        layoutExtensionButtons(extensionLayout());
        auto it = std::find(toolbarExtIDs_.begin(), toolbarExtIDs_.end(), id);
        if (it == toolbarExtIDs_.end() || prefersReducedMotion()) return;
        auto slot = it - toolbarExtIDs_.begin();
        bar_.extensions.buttons[slot].movement.start(from - bar_.extensions.cell(slot).center());
    };
    customizeSheet_.placeExtension = [this, placement, persist](const std::string& id, Vec2 point) {
        extensionLayout() = placement(id, point);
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
        if (tabOverviewOpen_) break;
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
        protectionSwitch_.blur();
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
    if (protectionSwitch_.frame.w > 0 && protectionSwitch_.input(localEv)) {
        if (ev.type == E::MouseDown) protectionShine_ = {};
        if (protectionSwitch_.state().pressed &&
            (ev.type == E::MouseDown || ev.type == E::MouseMove || ev.type == E::PointerLeave))
            protectionShine_.update(protectionSwitch_.bounds(), {localEv.x, localEv.y});
        return true;
    }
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
        else if (enabled && !slot.navigationPrivacy.trackers.empty()) stats = slot.navigationPrivacy;
        stats.upgraded |= slot.navigationPrivacy.upgraded;
        stats.stripped += slot.navigationPrivacy.stripped;
        stats.cookies += slot.navigationPrivacy.cookies;
        stats.fingerprints += slot.navigationPrivacy.fingerprints;
        stats.bounces += slot.navigationPrivacy.bounces;
        if (auto& error = slot.failure.error()) certificateError = error->errorCode <= -200 && error->errorCode >= -217;
    }
    const bool http = tab.address.starts_with("http://");
    int probesBlocked = stats.fingerprints;
    int cookiesBlocked = stats.cookies;
    int bouncesMitigated = stats.bounces;
    if (probesBlocked == 0 || cookiesBlocked == 0 || bouncesMitigated == 0) {
        for (const auto& t : stats.trackers) {
            std::string cat = t.category;
            std::transform(cat.begin(), cat.end(), cat.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
            if (stats.fingerprints == 0 && cat.find("fingerprint") != std::string::npos) probesBlocked += t.count;
            else if (stats.cookies == 0 && cat.find("cookie") != std::string::npos) cookiesBlocked += t.count;
            else if (stats.bounces == 0 && cat.find("bounce") != std::string::npos) bouncesMitigated += t.count;
        }
    }
    struct StatChip { std::string text; Vec4 color; float width = 0.f; };
    std::vector<StatChip> statChips;
    const auto green = c.darkMode ? Vec4::hex(0x30d158) : Vec4::hex(0x34c759);
    const auto purple = c.darkMode ? Vec4::hex(0xbf5af2) : Vec4::hex(0x9b4dca);
    const auto teal = c.darkMode ? Vec4::hex(0x40c8e0) : Vec4::hex(0x30b0c7);
    const auto orange = c.darkMode ? Vec4::hex(0xff9f0a) : Vec4::hex(0xff9500);
    const auto pink = c.darkMode ? Vec4::hex(0xff375f) : Vec4::hex(0xff2d55);
    const float chipAlpha = c.darkMode ? 0.22f : 0.14f;
    if (enabled) {
        if (probesBlocked > 0) statChips.push_back({std::to_string(probesBlocked) + (probesBlocked == 1 ? " probe" : " probes"), purple});
        if (cookiesBlocked > 0) statChips.push_back({std::to_string(cookiesBlocked) + (cookiesBlocked == 1 ? " cookie" : " cookies"), orange});
        if (bouncesMitigated > 0) statChips.push_back({std::to_string(bouncesMitigated) + (bouncesMitigated == 1 ? " bounce" : " bounces"), pink});
        if (stats.stripped > 0) statChips.push_back({std::to_string(stats.stripped) + (stats.stripped == 1 ? " link" : " links"), teal});
        if (stats.upgraded) statChips.push_back({"HTTPS", green});
    }
    const bool hasChips = !statChips.empty();
    int chipRowCount = 0;
    if (hasChips) {
        chipRowCount = 1;
        if (statChips.size() > 1) {
            float dx = 16.f;
            for (auto& chip : statChips) {
                const float tw = rendererRef_ ? rendererRef_->measureTextWidth(chip.text, 11.f, FontWeight::Semibold)
                                              : chip.text.size() * 6.5f;
                chip.width = std::max(54.f, tw + 18.f);
                if (dx > 16.f && dx + chip.width > 320.f) {
                    ++chipRowCount;
                    dx = 16.f;
                }
                dx += chip.width + 6.f;
            }
        }
    }
    const float chipSectionH = hasChips ? (statChips.size() == 1 ? 30.f : chipRowCount * 24.f + 6.f) : 0.f;
    const float rows = enabled ? stats.trackers.size() * 46.f : 0.f;
    const float listH = std::min(184.f, rows);
    const float h = 200.f + (web ? 38.f : 0.f) + (privateMode_ ? 34.f : 0.f) + chipSectionH + listH;
    privacyPopup_ = {clampf(privacyAnchor_.x - 168.f, 10.f, std::max(10.f, vpW_ - 346.f)),
                     privacyAnchor_.y + 11.f, 336.f, h};
    const auto b = privacyPopup_;
    GlassStyleOverride popStyle{};
    popStyle.cornerRadius = 24.f;
    auto xf = drawToolbarPopover(c, out, b, privacyAnchor_, progress, popStyle);
    privacyPopupHit_ = xf.rect(b);
    const ScopedPopoverTransform content(out, xf, b);
    auto label = [&](const std::string& text, float x, float y, float size, FontWeight weight, Vec4 ink, Vec4 clip = {}) {
        putTextCmd(c, out, text, b.x + x, b.y + y, size, weight, ink, 0, 2, clip);
    };
    auto fill = [&](Rect r, float radius, Vec4 color, Vec4 clip = {}) {
        out.uiOverlayRects.push_back(makeRectCmd(c, r, radius, color, {}, 0, {}, 0, 0, clip));
    };
    const auto symbol = certificateError ? "sf:exclamationmark.shield.fill" : http ? "sf:exclamationmark.triangle.fill" :
                        enabled ? "sf:shield.lefthalf.filled" : "sf:shield.slash.fill";
    const auto tint = certificateError ? Vec4::hex(0xff3b30) : http ? orange : enabled ? green : tc.textSecondary;
    putTextCmd(c, out, symbol, b.x + 30, b.y + 32, 25, FontWeight::Semibold, tint, 1, 2);
    const Vec4 hostClip{b.x + 51, b.y + 10, 270, 46};
    label(host.empty() ? (privateMode_ ? "Private Window" : "Start Page") : host, 54, 23, 15.f, FontWeight::Bold, tc.textPrimary, hostClip);
    label(!web ? (sd.effectiveAppName() + " Page") : certificateError ? "Certificate Warning" : http ? "Not Secure (HTTP)" :
          stats.upgraded ? "Automatically Upgraded to HTTPS" : "Connection is Secure (HTTPS)",
          54, 41, 12.f, FontWeight::Regular, tc.textSecondary, hostClip);
    float y = 62.f;
    if (privateMode_) {
        fill({b.x + 16, b.y + y, 304, 24}, 8, Vec4::rgba(purple.x, purple.y, purple.z, 0.14f));
        label("Private Browsing — Never Logged", 26, y + 12, 11.5f, FontWeight::Semibold, purple);
        y += 34.f;
    }
    if (!web) protectionSwitch_.frame = {};
    if (web) {
        // Seed the current site's value without playing a transition on open.
        if (protectionSwitch_.frame.w <= 0) {
            protectionSwitch_.animated = false;
            protectionSwitch_.setValue(enabled);
            protectionSwitch_.animated = !prefersReducedMotion();
        }
        label("Privacy Protections", 16, y + 14, 13.5f, FontWeight::Medium, tc.textPrimary);
        protectionSwitch_.overlay = true;
        protectionSwitch_.frame = {b.right() - 62, b.y + y + 3, 46, 22};
        protectionSwitch_.config.trackWidth = 46;
        protectionSwitch_.config.trackHeight = 22;
        protectionSwitch_.config.knobWidth = 26;
        protectionSwitch_.config.knobHeight = 18;
        protectionSwitch_.config.onTrackColor = tc.accentBlue;
        protectionSwitch_.config.showOnOffLabels = true;
        if (!protectionSwitch_.state().pressed && protectionSwitch_.value() != enabled)
            protectionSwitch_.setValue(enabled);
        protectionSwitch_.continuous = false;
        protectionSwitch_.onChange = [this](bool active) {
            if (bar_.selected < 0 || bar_.selected >= int(bar_.tabs.size())) return;
            const auto host = BrowserSettingsStore::normalizeHost(bar_.tabs[bar_.selected].address);
            if (host.empty() || !bar_.tabs[bar_.selected].isWebPage()) return;
            auto site = settingsStore_.siteSettingsForHost(host);
            site.contentBlockers = active;
            settingsStore_.setSiteSettingsForHost(host, site);
            WebEngine::shared().applySettings(settingsStore_.data());
            if (bar_.selected < int(webTabs_.size()) && webTabs_[bar_.selected].tab) {
                beginReloadHold(webTabs_[bar_.selected]);
                webTabs_[bar_.selected].tab->reload();
            }
            privacyScroll_ = 0;
        };
        const auto glassStart = out.glassOverlay.size();
        protectionSwitch_.draw(c, out);
        if (out.glassOverlay.size() > glassStart) {
            // The switch track is overlay UI. Composite the library's lens
            // after it so it refracts the track instead of sitting underneath.
            auto lens = out.glassOverlay.back();
            if (lens.pressAmount > 0)
                protectionShine_.apply(lens, xf.rect(protectionSwitch_.bounds()));
            out.glassOverlay.pop_back();
            DrawList::ScopedOverlayGroup aboveTrack(out, DrawList::OverlayLayer::Popover);
            out.glassOverlay.push_back(lens);
        }
        y += 38.f;
    }
    const Vec4 hairline = c.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, 0.11f) : Vec4::rgba(0.f, 0.f, 0.f, 0.085f);
    fill({b.x + 16, b.y + y, 304, 0.75f}, 0, hairline);
    std::string summary = "No known trackers found on this webpage";
    if (!enabled) summary = "Protections paused for this website";
    else if (stats.blocked) summary = std::to_string(stats.blocked) +
        (stats.blocked == 1 ? " tracker" : " trackers") + " prevented from profiling you";
    label(summary, 16, y + 21, 13.5f, FontWeight::Semibold, tc.textPrimary);
    y += 38.f;
    if (hasChips) {
        if (statChips.size() == 1) {
            const auto& chip = statChips[0];
            fill({b.x + 16, b.y + y, 304, 22}, 11.f, Vec4::rgba(chip.color.x, chip.color.y, chip.color.z, chipAlpha));
            label(chip.text, 26, y + 11, 11.5f, FontWeight::Semibold, chip.color);
        } else {
            float dx = 16.f;
            float cy = y;
            for (const auto& chip : statChips) {
                const float pw = chip.width;
                if (dx > 16.f && dx + pw > 320.f) {
                    dx = 16.f;
                    cy += 24.f;
                }
                fill({b.x + dx, b.y + cy + 1, pw, 20}, 10.f, Vec4::rgba(chip.color.x, chip.color.y, chip.color.z, chipAlpha));
                putTextCmd(c, out, chip.text, b.x + dx + pw * 0.5f, b.y + cy + 11, 11.f, FontWeight::Semibold, chip.color, 1, 2);
                dx += pw + 6.f;
            }
        }
        y += chipSectionH;
    }
    privacyTrackerList_ = {b.x + 16, b.y + y, 304, listH};
    privacyScroll_ = clampf(privacyScroll_, 0, std::max(0.f, rows - listH));
    std::sort(stats.trackers.begin(), stats.trackers.end(), [](auto& a, auto& b) {
        return a.count == b.count ? a.entity < b.entity : a.count > b.count;
    });
    const Vec4 clip{b.x + 16, b.y + y, 304, listH};
    float top = b.y + y - privacyScroll_;
    const Vec4 cardFill = c.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, 0.06f) : Vec4::rgba(0.f, 0.f, 0.f, 0.045f);
    const Vec4 redTint = c.darkMode ? Vec4::hex(0xff453a) : Vec4::hex(0xff3b30);
    for (const auto& t : stats.trackers) {
        if (top >= b.y + y + listH) break;
        if (top + 42 > b.y + y) {
            fill({b.x + 16, top, 304, 42}, 10.f, cardFill, clip);
            auto category = t.category;
            std::transform(category.begin(), category.end(), category.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
            std::string displayCat = t.category;
            Vec4 color = tc.accentBlue;
            if (category.find("fingerprint") != std::string::npos) { displayCat = "Fingerprinting"; color = purple; }
            else if (category.find("session") != std::string::npos || category.find("replay") != std::string::npos) { displayCat = "Session Replay"; color = purple; }
            else if (category.find("advertis") != std::string::npos) { displayCat = "Advertising"; color = orange; }
            else if (category.find("cookie") != std::string::npos) { displayCat = "Cookie"; color = Vec4::hex(0xffc92a); }
            else if (category.find("bounce") != std::string::npos) { displayCat = "Bounce"; color = pink; }
            else if (category.find("broker") != std::string::npos) { displayCat = "Data Broker"; color = pink; }
            else if (category.find("crypto") != std::string::npos) { displayCat = "Cryptomining"; color = redTint; }
            else if (category.find("social") != std::string::npos) { displayCat = "Social"; color = teal; }
            else if (category.find("email") != std::string::npos) { displayCat = "Email"; color = teal; }
            else if (category.find("analytic") != std::string::npos) { displayCat = "Analytics"; color = tc.accentBlue; }
            else if (!displayCat.empty()) { displayCat.front() = char(std::toupper((unsigned char)displayCat.front())); }
            float pillW = rendererRef_ ? std::max(68.f, rendererRef_->measureTextWidth(displayCat, 11.f, FontWeight::Semibold) + 18.f) : 88.f;
            Rect pill{b.right() - 44.f - pillW, top + 11, pillW, 20};
            Vec4 shortClip = clip;
            shortClip.z = std::max(90.f, pill.x - (b.x + 24.f));
            putTextCmd(c, out, t.entity, b.x + 26, top + 13, 13.f, FontWeight::Semibold, tc.textPrimary, 0, 2, shortClip);
            putTextCmd(c, out, t.owner, b.x + 26, top + 29, 11.5f, FontWeight::Regular, tc.textSecondary, 0, 2, shortClip);
            fill(pill, 10.f, Vec4::rgba(color.x, color.y, color.z, chipAlpha), clip);
            putTextCmd(c, out, displayCat, pill.center().x, pill.center().y, 11.f, FontWeight::Semibold, color, 1, 2, clip);
            putTextCmd(c, out, std::to_string(t.count), b.right() - 26, top + 21, 12.5f, FontWeight::Semibold, tc.textSecondary, 2, 2, clip);
        }
        top += 46.f;
    }
    if (!privateMode_) {
        const auto report = privacyEngine_.snapshot();
        const auto& ps = *report;
        fill({b.x + 16, b.bottom() - 90, 304, 0.75f}, 0, hairline);
        std::string total = "30-Day Total: " + std::to_string(ps.trackersPrevented) + " trackers prevented across " +
              std::to_string(ps.websitesPercent) + "% of sites";
        size_t split = total.size();
        if (rendererRef_) while (split && rendererRef_->measureTextWidth(total.substr(0, split), 12.f, FontWeight::Regular) > 304) {
            const auto word = total.rfind(' ', split - 1);
            if (word == std::string::npos) break;
            split = word;
        }
        label(total.substr(0, split), 16, h - 72, 12.f, FontWeight::Regular, tc.textSecondary);
        if (split < total.size()) label(total.substr(split + 1), 16, h - 56, 12.f, FontWeight::Regular, tc.textSecondary);
    }
    privacyReportButton_.frame = {b.x + 16, b.bottom() - 44, 148, 30};
    privacyWebsiteButton_.frame = {b.x + 172, b.bottom() - 44, 148, 30};
    privacyWebsiteButton_.setEnabled(web);
    privacyReportButton_.config.labelColor = tc.textPrimary;
    privacyWebsiteButton_.config.labelColor = web ? tc.textPrimary : tc.textDisabled;
    privacyReportButton_.draw(c, out);
    privacyWebsiteButton_.draw(c, out);
}

} // namespace safarium
