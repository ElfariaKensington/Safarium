#include "browser_toolbar.hpp"
#include "safarium_metrics.hpp"

namespace lg {
namespace {
constexpr auto regular = FontWeight::Regular;
ToolbarButton symbol(std::string name, float size = 16) {
    ToolbarButton b;
    b.symbol = "sf:" + name;
    b.size = size;
    return b;
}
void animate(Spring1D &s, float target, float dt) {
    s.target = target;
    s.step(dt);
}
enum Command {
    TogglePin = 1,
    Duplicate,
    Close,
    CloseOthers,
    CloseRight,
    SortTitle,
    SortSite,
    Reload,
    Copy,
    Edit,
    New,
    Sidebar,
    ShowOverview,
    Back,
    Forward,
    RecentBase = 50,
    TabBase = 100
};
} // namespace

Rect ToolbarGroup::cell(int i) const {
    if (i < 0 || i >= int(buttons.size()) || frame.w <= 0) return {};
    float w = frame.w / buttons.size();
    return {frame.x + i * w, frame.y, w, frame.h};
}
int ToolbarGroup::hit(Vec2 p) const {
    if (frame.w <= 0 || !frame.contains(p)) return -1;
    for (int i = 0; i < int(buttons.size()); ++i)
        if (buttons[i].enabled && cell(i).contains(p)) return i;
    return -1;
}
void ToolbarGroup::tick(float dt, int hovered, int pressed) {
    // Retain physical capture across drag-out. Only the local tint disarms.
    bool held = pressed >= 0 && pressed < int(buttons.size());
    press_.tick(dt, held);
    hovered_ = held ? -1 : hovered;
    pressed_ = held && pressed == hovered ? pressed : -1;
}
void ToolbarGroup::draw(const ElementContext &c, DrawList &out) const {
    if (buttons.empty() || frame.w <= 0) return;
    auto transform = drawToolbarSurface(c, out, frame, hovered_ >= 0, press_.lift.value, glassStyle);
    for (int i = 0; i < int(buttons.size()); ++i) {
        const auto &b = buttons[i];
        auto r = cell(i);
        if (separators && i > 0) drawToolbarDivider(c, out, {r.x - .5f, r.y + 8, 1, 20});
        auto center = drawToolbarIcon(c, out, r, b, i == hovered_, i == pressed_, transform);
        float emphasis = transform.interactive && b.enabled && (i == hovered_ || i == pressed_) ? 1.f : 0.f;
        drawToolbarBadge(c, out, center, b.badge, b.badgeColor, emphasis, b.enabled ? 1.f : .32f);
    }
}

BrowserToolbar::BrowserToolbar() {
    transition.duration = .25f;
    side_.buttons = {symbol("sidebar.left", 17), symbol("chevron.down", 12)};
    side_.buttons[0].opticalOffset = {3, -.5f};
    side_.buttons[0].opacity = 1;
    side_.buttons[0].pressedTint = 0;
    side_.buttons[0].highlightDiameter = 34;
    side_.buttons[1].highlightDiameter = 34;
    side_.buttons[1].hoverTint = .045f;
    side_.buttons[1].weight = FontWeight::Medium;
    side_.buttons[1].opticalOffset = {-2, 0};
    tabs.push_back({"Start Page", {}, {}});
}
Rect BrowserToolbar::downloadButton() const {
    return showDownloads ? tools_.cell(0) : Rect{};
}

void BrowserToolbar::layout(float w, float h) {
    float inset = sidebarVisible ? clampf(sidebarInset,0,std::max(0.f,w-416)) : 0.f;
    bool resized = w != width_ || h != height_ || inset != contentLeft_;
    contentLeft_ = inset;
    if (closeOffsets_.size() != tabs.size() && down_.part == Part::MiddleClose) cancel();
    if (resized || (down_.part == Part::Tab && closeOffsets_.size() != tabs.size())) {
        if (picked_) selected = original_;
        departing_ = -1;
        menu_.close();
        cancel();
    }
    width_ = w;
    height_ = h;
    if (tabs.empty()) tabs.push_back({"Start Page", {}, {}});
    selected = std::clamp(selected, 0, int(tabs.size()) - 1);
    const float slide = clampf(inset / safarium::Metrics::kSidebarWidth, 0, 1);
    const float cross = clampf((slide - .45f) / .45f, 0, 1);
    if (sidebarHeader_ != (cross >= .5f)) {
        sidebarHeader_ = cross >= .5f;
        side_.buttons = sidebarHeader_
            ? std::vector<ToolbarButton>{symbol("plus.square.on.square", 16), symbol("sidebar.left", 16)}
            : std::vector<ToolbarButton>{symbol("sidebar.left", 17), symbol("chevron.down", 12)};
    }
    const float openX = safarium::Metrics::kSidebarWidth - safarium::Metrics::kSidebarHeaderPadR
                        - safarium::Metrics::kSidebarHeaderCapW;
    side_.frame = {lerpf(95, openX, slide), 8, lerpf(64, 72, cross), 36};
    float left = showPageDisclosure && extensions.buttons.size() > 2 ? 167.5f : 166.5f;
    left = lerpf(left, safarium::Metrics::kSidebarWidth + 8, slide);
    nav_.buttons.clear();
    nav_.separators = true;
    if (canGoBack || canGoForward) {
        nav_.buttons.push_back(symbol("chevron.left", 16));
        nav_.buttons.back().enabled = canGoBack;
        nav_.buttons.back().opacity = 1;
        nav_.buttons.back().pressedTint = 0;
        nav_.buttons.back().opticalOffset = {.5f, -.5f};
        if (canGoForward) nav_.buttons.push_back(symbol("chevron.right", 15));
    }
    nav_.frame = {left, 8, 36.f * nav_.buttons.size() + (canGoForward ? 2.f : 0.f), 36};
    if (nav_.frame.w) left = nav_.frame.right() + 7;
    tools_.buttons.clear();
    if (showDownloads)
        tools_.buttons.push_back(symbol("arrow.down.circle", 16));
    else
        downloads.close();
    tools_.buttons.push_back(symbol("square.and.arrow.up", 15.5f));
    tools_.buttons.back().enabled = canShare;
    tools_.buttons.push_back(symbol("plus", 17));
    tools_.buttons.push_back(symbol("square.on.square", 15.5f));
    float tw = tools_.buttons.size() * 36.f + 4;
    if (showDownloads) {
        tools_.buttons[0].opticalOffset = {2.f, 0};
        tools_.buttons[0].hoverTint = 0;
        tools_.buttons[0].pressedTint = .065f;
    }
    int start = showDownloads ? 1 : 0;
    tools_.buttons[start].opticalOffset = {1.f, -1.65f};
    tools_.buttons[start + 1].opacity = 1;
    tools_.buttons[start + 1].opticalOffset = {-.7f, -.75f};
    tools_.buttons[start + 2].opticalOffset = {-1.15f, .25f};
    tools_.frame = {w - 8.5f - tw, 8, tw, 36};
    float ew = extensions.buttons.size() * 32.f + (extensions.buttons.size() == 2 ? 9.f : 8.f);
    if (canGoForward && extensions.buttons.size() == 2) ew += .5f;
    if (showPageDisclosure && extensions.buttons.size() > 2) ew = extensions.buttons.size() * 36.f + 1.5f;
    float gap = showPageDisclosure || extensions.buttons.size() == 2 ? 4.f : 10.f;
    extensions.frame = {};
    if (!extensions.buttons.empty() && tools_.frame.x - left - ew >= 172) {
        extensions.frame = {left, 8, ew, 36};
        left += ew + gap;
    }
    // CompactTabAddressBar.computeFillWidth and computeTrackCenterOffset.
    using namespace safarium::Metrics;
    const float available = std::max(1.f, std::floor(tools_.frame.x - left - gap));
    const float content = w - contentLeft_;
    visible_ = std::min(int(tabs.size()), std::max(1, 1 + int((available - 46) / 25)));
    first_ = std::clamp(first_, std::max(0, selected - visible_ + 1),
                        std::min(selected, int(tabs.size()) - visible_));
    auto pinned = [&](int i) { return tabs[i].pinned && i != selected; };
    int pins = 0;
    for (int i = first_; i < first_ + visible_; ++i) pins += pinned(i);
    const int regularCount = visible_ - pins;
    const float gaps = (pins ? kTabPinnedGroupGap : 0) + (regularCount - 1) * kTabInterGap;
    const float natural = pins * 36 + regularCount * compactNaturalTabWidth(content) + gaps;
    const float span = std::min(available, natural);
    const float travel = std::floor((available - span) / 2);
    const float offset = std::round(contentLeft_ + content / 2 - (left + available / 2));
    const float x = left + std::round((available - span) / 2 + clampf(offset, -travel, travel));
    track_ = {x, kControlTopY, span, kControlHeight};

    // CompactTabAddressBar.slotMetrics. Keep the same frames for paint and hit testing.
    const float pinWidth = pins ? clampf(std::floor((span - 120) / pins), 12, 36) : 0;
    const float remaining = std::max(0.f, span - pins * pinWidth - gaps);
    const float equal = std::floor(remaining / regularCount);
    const int others = regularCount - 1;
    const float active = others ? std::min(std::max(equal, remaining - 24 * others),
                                           std::max(equal, compactActiveMinWidth(span))) : equal;
    const float other = others ? std::floor((remaining - active) / others) : 0;
    int remainder = int(remaining - active - others * other);
    slots_.resize(visible_);
    float cursor = x;
    for (int j = 0; j < visible_; ++j) {
        const int i = first_ + j;
        float width = pinned(i) ? pinWidth : i == selected ? active : other;
        if (!pinned(i) && i != selected && remainder > 0) { ++width; --remainder; }
        if (j == visible_ - 1) width = track_.right() - cursor;
        slots_[j] = {cursor, track_.y, width, track_.h};
        cursor += width;
        if (j + 1 < visible_ && !pinned(i + 1))
            cursor += pinned(i) ? kTabPinnedGroupGap : kTabInterGap;
    }
    if (closeOffsets_.size() != tabs.size()) departing_ = -1;
    closeOffsets_.assign(tabs.size(), 0);
    auto button = downloadButton();
    downloads.layout({button.center().x + tools_.buttons[0].opticalOffset.x, 46}, w, h);
}
Rect BrowserToolbar::tabRect(int i) const {
    return i >= first_ && i - first_ < int(slots_.size()) ? slots_[i - first_] : Rect{};
}
TabControls BrowserToolbar::controls(Rect r, bool editor, bool hasIndicator) const {
    return tabControls(r, showPageDisclosure, selected > first_ && selected + 1 < first_ + visible_, editor,
                       hasIndicator);
}
BrowserToolbar::Hit BrowserToolbar::hit(Vec2 p) const {
    int i = hitTestTrafficLights(p, lights.offsetX, lights.offsetY, &lights);
    if (i >= 0) return {Part::Light, i};
    if ((i = side_.hit(p)) >= 0) return {Part::Side, i};
    if ((i = nav_.hit(p)) >= 0) return {Part::Nav, i};
    if ((i = extensions.hit(p)) >= 0) return {Part::Extension, i};
    if ((i = tools_.hit(p)) >= 0) return {Part::Tools, i};
    for (int j = first_; j < first_ + visible_; ++j) {
        auto r = tabRect(j);
        if (!r.contains(p)) continue;

        const bool editor = active_ && editing_ && j == selected;
        auto ui = controls(r, editor, bool(tabs[j].pageIndicator));
        if (!editor && closeOffsets_[j] > 0) ui.close = r.x + closeOffsets_[j];
        if (j != selected && r.w < 84) ui.close = r.w >= 58 ? r.x + 12 : -100;
        if (tabs.size() > 1 && !tabs[j].pinned && std::abs(p.x - ui.close) < 9 && std::abs(p.y - 26) < 10)
            return {Part::Close, j};
        if (j == selected && !tabs[j].address.empty() && std::abs(p.y - 26) <= 11) {
            if (std::abs(p.x - ui.page) <= 11 || (ui.disclosure && std::abs(p.x - ui.indicator) <= 10))
                return {Part::Page, j};
            if (std::abs(p.x - ui.reload) <= 10) return {Part::Reload, j};
        }
        if (editor) return {Part::Editor, j};
        return {Part::Tab, j};
    }
    return {};
}
bool BrowserToolbar::isEmptyTitlebar(float x, float y) const {
    return y < 52 && !menu_.isOpen() && !downloads.isOpen() && hit({x, y}).part == Part::Empty &&
           !tools_.frame.contains({x, y}) && !nav_.frame.contains({x, y});
}
void BrowserToolbar::send(Action a, int i) {
    if (onAction) onAction(a, i);
}
void BrowserToolbar::cancel() {
    down_ = {};
    dragging_ = false;
    drag_ = {};
    dragSlots_.clear();
    picked_ = false;
    original_ = -1;
    target_ = -1;
    hold_ = 0;
    edit_.handleMouseUp();
}
Rect BrowserToolbar::selectionRect() const {
    Rect pill = tabRect(selected).inset(3, 3);
    if (departing_ < 0) return pill;
    return transition.interpolate(previousPill_, pill, switchTime_);
}
void BrowserToolbar::beginSwitch(int i) {
    if (selected == i) return;
    previousPill_ = selectionRect();
    departing_ = -1;
    if (visible_ > 1 && selected >= first_ && selected < first_ + visible_ && i >= first_ &&
        i < first_ + visible_ && closeOffsets_.size() == tabs.size()) {
        previousSlots_.resize(visible_);
        for (int j = 0; j < visible_; ++j)
            previousSlots_[j] = tabRect(first_ + j);
        departing_ = selected;
        switchTime_ = 0;
    }
    focus_.snap(0);
    addressSlide_.elapsed = 0;
    selected = i;
    actionsVisible_ = false;
    hoveredTab_ = -1;
}
void BrowserToolbar::select(int i) {
    if (i < 0 || i >= int(tabs.size())) return;
    if (dragging_) cancel();
    beginSwitch(i);
    editing_ = false;
    layout(width_, height_);
    send(Action::Select, i);
}
static std::string editableAddress(const std::string &url) {
    if (url.starts_with("safarium://")) return {};
    auto scheme = url.find("://");
    if (scheme != std::string::npos && url.ends_with('/') &&
        url.find_first_of("/?#", scheme + 3) == url.size() - 1)
        return url.substr(0, url.size() - 1);
    return url;
}
void BrowserToolbar::focusAddress() {
    departing_ = -1;
    if (!editing_) {
        edit_ = TextEditState(editableAddress(tabs[selected].address));
    }
    editing_ = true;
    edit_.selectAll(time_);
    // Show the beginning of a long address on first focus.
    std::swap(edit_.selAnchor, edit_.caret);
}
void BrowserToolbar::newTab() {
    tabs.push_back({"Start Page", {}, {}});
    select(int(tabs.size()) - 1);
    focusAddress();
    send(Action::NewTab, selected);
}
void BrowserToolbar::closeTab(int i) {
    if (i < 0 || i >= int(tabs.size())) return;
    if (selected == i) {
        editing_ = false;
        addressSlide_.elapsed = 0;
        focus_.snap(0);
    }
    departing_ = -1;
    send(Action::Close, i);
}

void BrowserToolbar::applyOrder(const std::vector<int>& order) {
    auto original = std::move(tabs);
    tabs.clear();
    const int current = selected;
    for (int n : order) {
        if (n == current) selected = int(tabs.size());
        tabs.push_back(std::move(original[n]));
    }
    departing_ = -1;
    if (onReorder) onReorder(order);
    layout(width_, height_);
}

void BrowserToolbar::moveTab(int from, int to) {
    if (from == to || from < 0 || from >= int(tabs.size()) || to < 0 || to >= int(tabs.size())) return;
    std::vector<int> order;
    for (int j = 0; j < int(tabs.size()); ++j) if (j != from) order.push_back(j);
    order.insert(order.begin() + to, from);
    applyOrder(order);
}

void BrowserToolbar::openRecent() {
    int plus = showDownloads ? 2 : 1;
    auto cell = tools_.cell(plus);
    std::vector<ContextMenu::Item> items = {{"Recently Closed Tabs", 0, false}};
    items.front().reserveIcon = true;
    for (int i = 0; i < std::min(20, int(recentlyClosed.size())); ++i) {
        auto &tab = recentlyClosed[i];
        ContextMenu::Item item{tab.title.empty() ? "Start Page" : tab.title, RecentBase + i};
        item.artwork = tab.favicon;
        if (!item.artwork) {
            item.symbol = "sf:globe";
            item.symbolSize = 10.5f;
        }
        items.push_back(std::move(item));
    }
    items.push_back({});
    ContextMenu::Item customize{"Customize Toolbar…", 0, true, {}, "sf:wrench"};
    customize.action = [this] { send(Action::CustomizeToolbar, -1); };
    items.push_back(std::move(customize));
    recentMenu_ = true;
    menu_.openPullDown({std::round(cell.x), cell.bottom() - 1}, std::move(items), width_ + popupRoom_, height_,
                       recentlyClosed.empty() ? 187.f : 453.f);
    menu_.trackOpeningPress(mouse_);
}
void BrowserToolbar::context(Hit h) {
    if (h.part == Part::Tools && h.i == (showDownloads ? 2 : 1)) {
        openRecent();
        return;
    }
    menuTab_ = selected;
    std::vector<ContextMenu::Item> items;
    if (h.part == Part::Extension) {
        items = {{"Manage Extension…"}};
        items.front().action = [this, i = h.i] { send(Action::ManageExtension, i); };
        if (prepareExtensionMenu) prepareExtensionMenu(h.i, items);
        menu_.open(mouse_, std::move(items), width_, height_, true, 155);
        return;
    }
    if (h.part == Part::Tab || h.part == Part::Close || h.part == Part::Page || h.part == Part::Reload) {
        menuTab_ = h.i;
        items = {{tabs[h.i].pinned ? "Unpin Tab" : "Pin Tab", TogglePin},
                 {"Duplicate Tab", Duplicate},
                 {},
                 {"Close Tab", Close},
                 {"Close Other Tabs", CloseOthers, tabs.size() > 1},
                 {"Close Tabs to the Right", CloseRight, h.i + 1 < int(tabs.size())},
                 {},
                 {"Arrange Tabs By", 0, tabs.size() > 1, {{"Title", SortTitle}, {"Website", SortSite}}}};
        if (prepareTabMenu) prepareTabMenu(h.i, items);
    } else if (h.part == Part::Editor) {
        items = {{"Copy Address", Copy, !edit_.text.empty()}, {"Select All", Edit}};
    } else if (mouse_.y < 52) {
        items = {{"New Tab", New}, {"Show All Tabs", ShowOverview}, {}, {"Toggle Sidebar", Sidebar}};
    } else {
        items = {{"Back", Back, canGoBack},
                 {"Forward", Forward, canGoForward},
                 {"Reload Page", Reload},
                 {},
                 {"Copy Address", Copy, !tabs[selected].address.empty()}};
    }
    menu_.open(mouse_, std::move(items), width_, height_);
}
void BrowserToolbar::command(int id) {
    int i = menuTab_;
    if (id <= 0) return;
    if (id >= RecentBase && id < TabBase) {
        int index = id - RecentBase;
        if (index < int(recentlyClosed.size())) send(Action::Reopen, index);
        return;
    }
    if (id >= TabBase) {
        select(id - TabBase);
        return;
    }
    if (i < 0 || i >= int(tabs.size())) return;
    switch (id) {
    case TogglePin: {
        bool pin = tabs[i].pinned = !tabs[i].pinned;
        int at = 0;
        for (auto &tab : tabs)
            at += tab.pinned;
        at -= pin;
        moveTab(i, at);
        send(Action::Pin, at);
        break;
    }
    case Duplicate:
        send(Action::Duplicate, i);
        break;
    case Close:
        closeTab(i);
        break;
    case CloseOthers:
    case CloseRight:
        for (int j = int(tabs.size()) - 1; j >= 0; --j)
            if (j > i || (id == CloseOthers && j < i)) closeTab(j);
        break;
    case SortTitle:
    case SortSite: {
        std::vector<int> order;
        for (int j = 0; j < int(tabs.size()); ++j)
            order.push_back(j);
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
            if (tabs[a].pinned != tabs[b].pinned) return tabs[a].pinned;
            return id == SortTitle ? tabs[a].title < tabs[b].title : tabs[a].address < tabs[b].address;
        });
        applyOrder(order);
        break;
    }
    case Reload:
        send(Action::Reload, i);
        break;
    case Copy:
        setClipboardText(editing_ ? edit_.text : tabs[i].address);
        send(Action::CopyAddress, i);
        break;
    case Edit:
        if (editing_)
            edit_.selectAll(time_);
        else
            focusAddress();
        break;
    case New:
        newTab();
        break;
    case Sidebar:
        send(Action::Sidebar, selected);
        break;
    case ShowOverview:
        send(Action::Overview, selected);
        break;
    case Back:
        send(Action::Back, i);
        break;
    case Forward:
        send(Action::Forward, i);
        break;
    }
}
void BrowserToolbar::activate(Hit h) {
    menuTab_ = selected;
    switch (h.part) {
    case Part::Light:
        if (windowAction) windowAction(h.i);
        break;
    case Part::Nav:
        send(h.i == 0 ? Action::Back : Action::Forward, selected);
        break;
    case Part::Extension:
        send(Action::Extension, h.i);
        break;
    case Part::Side:
        if (sidebarHeader_ && !h.i) newTab();
        else if (sidebarHeader_ || !h.i)
            send(Action::Sidebar, selected);
        else {
            std::vector<ContextMenu::Item> items = {{"New Tab", New}, {}};
            for (int i = 0; i < int(tabs.size()); ++i)
                items.push_back({tabs[i].title, TabBase + i});
            menu_.open({side_.frame.x, 47}, std::move(items), width_, height_, false);
        }
        break;
    case Part::Tools:
        switch (h.i + (showDownloads ? 0 : 1)) {
        case 0:
            downloads.toggle();
            break;
        case 1:
            send(Action::Share, selected);
            break;
        case 2:
            newTab();
            break;
        case 3:
            send(Action::Overview, selected);
            break;
        }
        break;
    case Part::Reload:
        send(Action::Reload, selected);
        break;
    case Part::Page:
        if (preparePageMenu) preparePageMenu();
        if (!pageItems.empty())
            menu_.openPopover({std::floor(controls(tabRect(selected), false, false).page), 43}, pageItems, width_,
                              height_);
        else
            menu_.open({tabRect(selected).right() - 220, 47},
                       {{"Reload Page", Reload}, {"Edit Address", Edit}, {"Copy Address", Copy}}, width_, height_,
                       false);
        break;
    case Part::Close:
        closeTab(h.i);
        break;
    case Part::Tab:
        if (h.i == selected)
            focusAddress();
        else
            select(h.i);
        break;
    default:
        break;
    }
}

bool BrowserToolbar::input(const InputEvent &e) {
    using E = InputEvent;
    if (e.type == E::FocusGained) {
        active_ = true;
        return false;
    }
    if (e.type == E::FocusLost || e.type == E::Cancel) {
        recentMenu_ = false;
        departing_ = -1;
        if (e.type == E::FocusLost) {
            active_ = false;
            if (!editing_) addressSlide_.elapsed = 0;
            focus_.snap(0);
        }
        if (picked_) selected = original_;
        cancel();
        menu_.close();
        downloads.close();
        hover_ = {};
        mouse_ = {-100, -100};
        return false;
    }
    if (e.type == E::PointerLeave) {
        if (down_.part == Part::Tab) return true;
        dwell_ = 0;
        hover_ = {};
        mouse_ = {-100, -100};
        downloads.input(e);
        menu_.input(e);
        return false;
    }
    if (e.type != E::MouseMove || (hover_.part != Part::Tab && (mouse_ - Vec2{e.x, e.y}).lenSq() > 4))
        dwell_ = 0;
    if (e.type != E::KeyDown) mouse_ = {e.x, e.y};
    if (e.type == E::KeyDown && e.ctrl && e.keyCode == KeyCode::Tab) {
        menu_.close();
        downloads.close();
        recentMenu_ = false;
    }
    if (menu_.isOpen()) {
        bool page = menu_.anchored();
        int id = menu_.input(e);
        if (!menu_.isOpen()) recentMenu_ = false;
        if (id && page) {
            if (onPageItem) onPageItem(id);
        } else if (id)
            command(id);
        return true;
    }
    if (downloads.isOpen() && downloads.input(e)) return true;
    Hit h = hit(mouse_);
    if (e.type == E::MiddleMouseDown) {
        if (down_.part != Part::Empty) return false;
        // Capture the tab, including its accessories, without selecting it.
        for (int i = first_; i < first_ + visible_; ++i) {
            if (tabRect(i).contains(mouse_) && !tabs[i].pinned && tabs.size() > 1) {
                down_ = {Part::MiddleClose, i};
                return true;
            }
        }
        return false;
    }
    if (e.type == E::MiddleMouseUp) {
        if (down_.part != Part::MiddleClose) return false;
        int i = down_.i;
        cancel();
        if (i < int(tabs.size()) && tabs.size() > 1 && !tabs[i].pinned && tabRect(i).contains(mouse_)) closeTab(i);
        return true;
    }
    if (e.type == E::KeyDown) {
        if (down_.part != Part::Empty && e.keyCode != KeyCode::Escape) {
            if (picked_) selected = original_;
            cancel();
        }
        if (e.keyCode == KeyCode::Escape) {
            bool used = editing_ || down_.part != Part::Empty;
            if (picked_) selected = original_;
            editing_ = false;
            cancel();
            return used;
        }
        if (e.cmd || e.ctrl) {
            if (e.keyCode == KeyCode::Tab ||
                (e.shift && (e.ch == '[' || e.ch == ']' || e.ch == '{' || e.ch == '}'))) {
                bool back = e.keyCode == KeyCode::Tab ? e.shift : (e.ch == '[' || e.ch == '{');
                int count = int(tabs.size());
                if (count > 1) select(nextTabIndex(selected, count, back));
                return true;
            }
            if (e.ch == 'l' && e.alt && showDownloads) {
                editing_ = false;
                downloads.toggle();
                return true;
            }
            if (editing_ && e.ch == 'c' && edit_.selMin() == 0 && edit_.selMax() == edit_.text.size() &&
                edit_.text == editableAddress(tabs[selected].address) && !edit_.text.empty()) {
                setClipboardText(tabs[selected].address);
                return true;
            }
            if (e.ch == 'l') {
                focusAddress();
                return true;
            }
            if (!e.shift && e.ch == 't') {
                newTab();
                return true;
            }
            if (e.ch == 'w') {
                closeTab(selected);
                return true;
            }
            if (e.ch >= '1' && e.ch <= '9') {
                select(e.ch == '9' ? int(tabs.size()) - 1 : e.ch - '1');
                return true;
            }
        }
        if (!editing_) return false;
        if (edit_.handleKey(e, time_) == TextEditAction::Submitted) {
            editing_ = false;
            if (!edit_.text.empty()) {
                if (edit_.text != editableAddress(tabs[selected].address)) tabs[selected].address = edit_.text;
                send(Action::Navigate, selected);
            }
        }
        return true;
    }
    if (e.type == E::ContextMenu) {
        if (picked_) selected = original_;
        cancel();
        context(h);
        return true;
    }
    if (editing_ && active_ && drawAddressContent && addressPanel().contains(mouse_) && e.type != E::KeyDown &&
        down_.part != Part::Editor) {
        if (addressInput) addressInput(e, addressPanel());
        return true;
    }
    if (e.type == E::MouseDown) {
        cancel();
        if (h.part == Part::Page && !pageItems.empty()) {
            editing_ = false;
            activate(h);
            menu_.trackOpeningPress(mouse_);
            return true;
        }
        if (h.part == Part::Editor)
            edit_.handleMouseDown(e.x, e.clickCount, e.shift, time_);
        else
            editing_ = false;
        down_ = h;
        original_ = selected;
        origin_ = mouse_;
        return h.part != Part::Empty;
    }
    if (e.type == E::MouseMove) {
        if (down_.part == Part::Editor) edit_.handleMouseDrag(e.x, time_);
        if (down_.part == Part::Tab && (dragging_ || (mouse_ - origin_).len() > 4)) {
            if (!dragging_) {
                dragSlots_.resize(visible_);
                for (int j = 0; j < visible_; ++j)
                    dragSlots_[j] = tabRect(first_ + j);
                picked_ = dragging_ = true;
                selected = target_ = down_.i;
                addressSlide_.elapsed = 0;
                focus_.snap(0);
                departing_ = -1;
            }
            updateDrag();
        }
        return down_.part != Part::Empty || h.part != Part::Empty;
    }
    if (e.type == E::MouseUp) {
        auto pressed = down_;
        bool drag = dragging_;
        bool picked = picked_;
        bool fast = hold_ == 0;
        int original = original_;
        if (drag) updateDrag();
        bool detached = drag_.outside;
        int to = target_;
        cancel();
        if (drag) {
            if (!detached) {
                moveTab(pressed.i, to);
                send(Action::Select, selected);
            } else {
                selected = original;
                if (onTabDetach) onTabDetach(pressed.i, mouse_);
            }
        } else if (picked) {
            if (tabRect(pressed.i).contains(mouse_))
                select(pressed.i);
            else
                select(original);
        } else if (pressed == h) {
            // Retain contact feedback even for a click entirely between frames.
            if (fast) {
                if (h.part == Part::Side) side_.tick(0, h.i, h.i);
                if (h.part == Part::Nav) nav_.tick(0, h.i, h.i);
                if (h.part == Part::Tools) tools_.tick(0, h.i, h.i);
                if (h.part == Part::Extension) extensions.tick(0, h.i, h.i);
            }
            activate(h);
        }
        return pressed.part != Part::Empty;
    }
    return false;
}

void BrowserToolbar::updateDrag() {
    drag_.update(track_, mouse_);
    if (drag_.outside) return;
    // Use the same boundaries as hit testing, including an exact center
    // drop, and keep pinned and unpinned tabs in their own groups.
    int to = selected;
    for (int j = first_; j < first_ + visible_; ++j) {
        if (tabRect(j).contains(mouse_) && tabs[j].pinned == tabs[selected].pinned) {
            to = j;
            break;
        }
    }
    target_ = to;
}

void BrowserToolbar::tick(float dt) {
    time_ += dt;
    if (departing_ >= 0) {
        switchTime_ += dt;
        if (switchTime_ >= .246f || previousSlots_.size() != size_t(visible_)) departing_ = -1;
    }
    menu_.tick(dt);
    if (!menu_.isOpen()) recentMenu_ = false;
    downloads.tick(dt);
    auto previousHover = hover_;
    hover_ = menu_.isOpen() || downloads.isOpen() ? Hit{} : hit(mouse_);

    if (previousHover == hover_ && down_.part == Part::Empty && active_)
        dwell_ += dt;
    else if (previousHover.part == Part::Tab && previousHover.i != selected &&
             hover_.part == Part::Tab && dwell_ >= toolTipDelay)
        dwell_ = std::max(0.f, toolTipDelay - .04f);
    else
        dwell_ = 0;
    if (down_.part != Part::Empty && down_ == hover_ && !dragging_) {
        hold_ += dt;
        if (hold_ > .075f && down_.part == Part::Tab && down_.i != selected) {
            picked_ = true;
            beginSwitch(down_.i);
        }
        if (hold_ > .50f && down_.part == Part::Tools && down_.i + (showDownloads ? 0 : 1) == 2) {
            cancel();
            openRecent();
        }
    }
    auto group = [&](ToolbarGroup &g, Part part) {
        int i = hover_.part == part ? hover_.i : -1;
        if (part == Part::Tools && recentMenu_) {
            int plus = showDownloads ? 2 : 1;
            g.tick(dt, plus, plus);
        } else
            g.tick(dt, i, down_.part == part ? down_.i : -1);
    };
    group(side_, Part::Side);
    group(nav_, Part::Nav);
    group(extensions, Part::Extension);
    group(tools_, Part::Tools);
    const bool overTab = hover_.part == Part::Tab || hover_.part == Part::Editor || hover_.part == Part::Close ||
                         hover_.part == Part::Page || hover_.part == Part::Reload;
    hoveredTab_ = overTab && !dragging_ && departing_ < 0 && !menu_.isOpen() && !downloads.isOpen() ? hover_.i : -1;
    actionsVisible_ = hoveredTab_ == selected;
    addressSlide_.tick(dt, editing_);
    animate(focus_, editing_ && active_ && addressSlide_.elapsed >= .115f, dt);

    if (!dragging_) return;
    drag_.tick(dt);
    drag_.reflow(dragSlots_, track_, selected - first_, target_ - first_, tabRect(selected).w, dt);
}

void BrowserToolbar::drawTab(const ElementContext &c, DrawList &out, Renderer &renderer, int i, Rect r, bool moving,
                             bool current) {
    const auto &tab = tabs[i];
    bool dark = c.darkMode;
    float over = departing_ < 0 && i == hoveredTab_ ? 1.f : 0.f;
    float alpha = c.windowActive || current ? 1.f : .72f;
    float cy = r.center().y;
    if (!moving && !current && over > .001f) {
        out.uiMainRects.push_back(makeRectCmd(c, r.inset(3, 3), 15, toolbarInk(c, .05f * over)));
    }
    if (!current && (tab.pinned || r.w < 84)) {
        const float size = std::min(16.f, r.w - 2);
        Rect icon{r.center().x - size / 2, cy - size / 2, size, size};
        if (over && !tab.pinned && !moving && r.w >= 58)
            drawTabClose(c, out, {r.x + 12, cy}, down_ == Hit{Part::Close, i});
        if (tab.favicon)
            drawToolbarArtwork(c, out, tab.favicon, icon, alpha, 0);
        else
            putTextCmd(c, out, tab.address.empty() ? "sf:star" : "sf:globe", r.center().x, cy,
                       std::min(size, 13.f), regular, toolbarInk(c, .51f * alpha), 1);
        return;
    }
    const bool address = current && !moving && active_ && i == selected;
    const bool editor = address && editing_;
    const auto resting = controls(r, false, bool(tab.pageIndicator));
    const auto ui = editor ? controls(r, true, bool(tab.pageIndicator)) : resting;
    bool disclosure = ui.disclosure;
    auto pageIcon = [&](float opacity) { drawMoreOptions(c, out, {ui.page, cy}, alpha * opacity); };
    if (current && tab.address.empty() && !active_) {
        const std::string prompt = "Search or enter website name";
        float w = renderer.measureTextWidth(prompt, 13, FontWeight::Medium);
        float x = std::max(r.x + 13, r.center().x - (w + 21) * .5f);
        putTextCmd(c, out, "sf:magnifyingglass", x + 6, cy, 12, regular, toolbarInk(c, .50f), 1);
        putTextCmd(c, out, prompt, x + 19, cy - .5f, 13, FontWeight::Medium, toolbarInk(c, .50f), 0, 1,
                   {r.x + 10, r.y, r.w - 20, r.h});
        return;
    }
    bool page = current && !tab.address.empty() && !tab.address.starts_with("safarium://");
    std::string label = page ? tab.address : tab.title;
    if (page) {
        auto scheme = label.find("://");
        if (scheme != std::string::npos) label.erase(0, scheme + 3);
        label = label.substr(0, label.find_first_of("/?#"));
        // Keep the editable URL intact while showing just the host at rest.
        if (auto user = label.rfind('@'); user != std::string::npos) label.erase(0, user + 1);
        if (auto port = label.rfind(':');
            port != std::string::npos && (label.front() != '[' || label.find(']') < port))
            label.resize(port);
        if (label.rfind("www.", 0) == 0) label.erase(0, 4);
        if (label.empty()) label = tab.title.empty() ? tab.address : tab.title;
    }
    auto layout = layoutTabLabel(renderer, r, label, current, !tab.address.empty(), i == first_, showPageDisclosure,
                                 selected > first_ && selected + 1 < first_ + visible_, bool(tab.pageIndicator),
                                 address ? addressSlide_.progress() : 0);
    if (layout.icon.w == 0) return;
    label = std::move(layout.label);
    auto icon = layout.icon;
    float titleX = layout.titleX, left = layout.left, right = layout.right;
    if (editor) {
        const bool empty = tab.address.empty();
        const bool closable = tabs.size() > 1 && !tab.pinned;
        const float hot = clampf(over, 0, 1);
        const float reveal = closable ? hot : 0.f;
        const float start = titleX + 2;
        const float reloadX = ui.reload;
        const float end = empty ? r.right() - 14 : ui.trailing;
        // Exchanging the site icon for Close must not shift the selection,
        // caret, or horizontal scroll position.
        if (reveal < 1) {
            if (tab.favicon && !empty)
                drawToolbarArtwork(c, out, tab.favicon, icon, 1, 0);
            else
                putTextCmd(c, out, empty ? "sf:magnifyingglass" : "sf:globe", icon.center().x, cy - .5f, 13,
                           regular, toolbarInk(c, .51f), 1);
        }
        if (reveal > .001f) drawTabClose(c, out, {ui.close, cy}, down_.part == Part::Close);
        if (!empty) {
            pageIcon(dark && (active_ || c.blackBackdrop) ? .82f : disclosure ? .51f : .41f);
            if (disclosure)
                putTextCmd(c, out, "sf:chevron.down", ui.indicator, cy + .5f, 10, FontWeight::Medium,
                           toolbarInk(c, .52f), 1);
            if (hot > .001f) drawTabReload(c, out, {reloadX, cy}, hot * .52f);
        }
        drawAddressText(c, out, renderer, {start, r.y, end - start, r.h}, edit_, "Search or enter website name",
                        addressSelectionColor);
        return;
    }
    if (moving) over = 1;
    bool close = tabs.size() > 1 && !tab.pinned && over > .02f;
    bool popup = page && menu_.anchored();
    bool reload = page && !popup && over > .1f && (moving || !picked_);
    if (page) {
        if (reload) {
            drawTabReload(c, out, {ui.reload, cy}, alpha * over * .56f);
        }
        if (disclosure && tab.pageIndicator)
            tab.pageIndicator(c, out, {ui.indicator - 9, cy - 9, 18, 18}, 1);
        else if (popup || disclosure)
            putTextCmd(c, out, "sf:chevron.down", ui.indicator, cy + .5f, 10, FontWeight::Medium,
                       toolbarInk(c, .52f * alpha), 1);
        pageIcon(dark && (active_ || c.blackBackdrop) ? .82f : disclosure ? .51f : .41f);
    }
    bool shared = layout.shared;
    float closeX = layout.closeX;
    if (!moving && departing_ < 0) closeOffsets_[i] = closeX - r.x;
    if (close) {
        drawTabClose(c, out, {closeX, cy}, down_ == Hit{Part::Close, i});
    }
    if (!close || !shared) {
        if (tab.favicon)
            drawToolbarArtwork(c, out, tab.favicon, icon, alpha, dark && current ? 1.f : 0.f);
        else
            putTextCmd(c, out, tab.address.empty() ? "sf:star" : "sf:globe",
                       icon.center().x + (tab.address.empty() ? 1.f : 0.f), cy - (tab.address.empty() ? 1.5f : .5f),
                       13, regular, toolbarInk(c, tab.address.empty() ? .5f : .51f * alpha), 1);
    }
    if (reload || (popup && !disclosure)) {
        right = std::min(right, reload ? ui.reload - 8 : ui.page - 29);
        label = fitToolbarLabel(renderer, label, right - titleX - 1.5f);
    }
    drawTabLabel(c, out, label, titleX, cy, left, right, current);
}

void BrowserToolbar::drawTabs(const ElementContext &c, DrawList &out, Renderer &renderer) {
    drawTabTrack(c, out, track_);
    for (int i = first_ + 1; i < first_ + visible_; ++i) {
        if (i == selected || i - 1 == selected || tabs[i].pinned || tabs[i-1].pinned || dragging_) continue;
        drawTabDivider(c, out, {tabRect(i).x, track_.center().y},
                       (showPageDisclosure && i == first_ + 1 ? .08f : .15f) *
                           (hoveredTab_ == i || hoveredTab_ == i - 1 ? 0.f : 1.f));
    }
    if (!dragging_) {
        Rect pill = selectionRect();
        const bool compactHover = !showPageDisclosure && actionsVisible_ && !editing_ && pill.w < 170;
        drawTabSurface(c, out, pill, departing_ < 0 && actionsVisible_, editing_, compactHover,
                       tabs[selected].address.empty());
        drawFocusRing(c, out, pill, focus_.value);
    }
    for (int i = first_; i < first_ + visible_; ++i) {
        if (dragging_ && down_.i == i) continue;
        Rect r = dragging_ ? dragSlots_[i - first_] : tabRect(i);
        // The selection slides continuously. Keep outgoing text at its old
        // anchor and cross through zero before revealing the new title or URL.
        bool current = i == selected;
        float opacity = 1;
        if (departing_ >= 0 && previousSlots_.size() == size_t(visible_)) {
            const Rect old = previousSlots_[i - first_];
            if (i == departing_ || current) {
                if (switchTime_ < .098f) {
                    current = i == departing_;
                    r = old;
                    opacity = clampf(1 - switchTime_ / .098f, 0, 1);
                } else {
                    opacity = clampf((switchTime_ - .098f) / .135f, 0, 1);
                }
                opacity = opacity * opacity * (3 - 2 * opacity);
            } else {
                r = transition.interpolate(old, r, switchTime_);
            }
        }
        const auto rectStart = out.uiMainRects.size(), textStart = out.texts.size(), imageStart = out.images.size();
        drawTab(c, out, renderer, i, r, false, current);
        if (opacity < 1) {
            for (auto j = rectStart; j < out.uiMainRects.size(); ++j) {
                out.uiMainRects[j].fillColor.w *= opacity;
                out.uiMainRects[j].borderColor.w *= opacity;
            }
            for (auto j = imageStart; j < out.images.size(); ++j)
                out.images[j].style.opacity *= opacity;
            for (auto j = textStart; j < out.texts.size(); ++j)
                out.texts[j].color.w *= opacity;
        }
    }
    if (dragging_) drawDrag(c, out, renderer);
}

void BrowserToolbar::drawDrag(const ElementContext &c, DrawList &out, Renderer &renderer) {
    Rect home = tabRect(selected);
    float t = drag_.progress();
    Rect card = drag_.frame(home, track_, origin_, mouse_);
    float width = card.w, height = card.h;
    bool overflow =
        out.popupTarget && (card.y < 0 || card.bottom() > height_ || card.x < 0 || card.right() > width_);
    DrawList &layer = overflow ? *out.popupTarget : out;
    if (overflow) {
        layer.popupFrame = card.inset(-12);
        layer.popupIgnoresMouse = true;
    }
    drawLiftedTab(c, layer, card, t);
    const float imageAlpha = clampf((t - .25f) * 2, 0, 1);
    if (imageAlpha > 0) {
        const auto first = layer.uiOverlayRects.size(), label = layer.texts.size(), image = layer.images.size();
        if (drawDragPreview)
            drawDragPreview(c, layer, selected, card);
        else
            putTextCmd(c, layer, fitToolbarLabel(renderer, tabs[selected].title, width - 12), card.center().x,
                       card.center().y, 13, regular, toolbarInk(c, .86f), 1, 2, {card.x, card.y, width, height});
        for (auto j = first; j < layer.uiOverlayRects.size(); ++j) {
            auto &rect = layer.uiOverlayRects[j];
            rect.fillColor.w *= imageAlpha;
            rect.borderColor.w *= imageAlpha;
            rect.shadowColor.w *= imageAlpha;
        }
        for (auto j = image; j < layer.images.size(); ++j)
            layer.images[j].style.opacity *= imageAlpha;
        for (auto j = label; j < layer.texts.size(); ++j)
            layer.texts[j].color.w *= imageAlpha;
        if (imageAlpha >= 1) return;
    }
    DrawList lifted;
    drawTab(c, lifted, renderer, selected, {card.x - 2.5f, card.center().y - 18, width + 5, 36}, true, true);
    for (auto &image : lifted.images) {
        image.style.layer = ImageLayer::Overlay;
        image.style.opacity *= 1 - imageAlpha;
        image.afterRects += layer.uiOverlayRects.size();
        layer.images.push_back(std::move(image));
    }
    for (auto &rect : lifted.uiMainRects) {
        rect.fillColor.w *= 1 - imageAlpha;
        rect.borderColor.w *= 1 - imageAlpha;
        layer.uiOverlayRects.push_back(rect);
    }
    for (auto &text : lifted.texts) {
        text.tier = 2;
        text.color.w *= 1 - imageAlpha;
        layer.texts.push_back(std::move(text));
    }
}

Rect BrowserToolbar::addressPanel() const {
    float w = std::max(0.f, std::min(576.f, width_ - contentLeft_ - 16));
    float x = clampf(tabRect(selected).center().x - w / 2, contentLeft_ + 8, std::max(contentLeft_ + 8, width_ - w - 8));
    return {x, 49, w, std::max(0.f, std::min(addressPanelHeight, height_ - 57))};
}
void BrowserToolbar::drawToolTip(const ElementContext &c, DrawList &out, Renderer &renderer) const {
    float delay = editing_ && hover_.part == Part::Page ? toolTipDelay * 2 : toolTipDelay;
    if (!active_ || dwell_ < delay || toolTipDelay < 0 || down_.part != Part::Empty || menu_.isOpen() ||
        downloads.isOpen())
        return;
    if (editing_ && hover_.part == Part::Editor) return;
    if (hover_.part == Part::Tab) {
        if (!showTabPreviews || editing_ || hover_.i == selected || hover_.i < 0 || hover_.i >= int(tabs.size())) return;
        // TabHoverPreviewController: 276 x 224 card, 60 pt footer, 6 pt clearance.
        const auto &tab = tabs[hover_.i];
        const auto anchor = tabRect(hover_.i);
        const float w = std::min(width_, 276.f);
        Rect box{clampf(std::round(anchor.center().x - w / 2), 0, width_ - w), anchor.bottom() + 6, w, 224};
        ElementContext preview = c;
        if (preview.blackBackdrop) preview.darkMode = false;
        drawFloatingPanel(preview, out, box, panelStyle);
        if (drawDragPreview)
            drawDragPreview(preview, out, hover_.i, {box.x, box.y, w, box.h - 60});
        Vec4 clip{box.x + 15, box.bottom() - 60, w - 30, 60};
        auto host = tab.address;
        auto pos = host.find("://");
        if (pos != std::string::npos) host.erase(0, pos + 3);
        host = host.substr(0, host.find_first_of("/?#"));
        if (auto user = host.rfind('@'); user != std::string::npos) host.erase(0, user + 1);
        if (host.starts_with("www.")) host.erase(0, 4);
        if (tab.address.empty()) host = "Favorites & Recently Viewed";
        putTextCmd(c, out, fitToolbarLabel(renderer, tab.title, w - 30), clip.x, box.bottom() - 40, 13,
                   FontWeight::Semibold, toolbarInk(preview, .92f), 0, 2, clip);
        putTextCmd(c, out, host, clip.x, box.bottom() - 21, 11, regular, toolbarInk(preview, .58f), 0, 2, clip);
        return;
    }
    std::string label;
    switch (hover_.part) {
    case Part::Side:
        label = sidebarHeader_ ? (hover_.i ? "Hide sidebar" : "New Tab") : (hover_.i ? "Show tab groups" : "Show sidebar");
        break;
    case Part::Nav:
        label = hover_.i ? "Go forward" : "Go back";
        break;
    case Part::Extension:
        if (hover_.i < int(extensions.buttons.size())) label = extensions.buttons[hover_.i].toolTip;
        break;
    case Part::Tools: {
        static const char *labels[] = {"Show downloads", "Share", "New tab", "Show tab overview"};
        label = labels[hover_.i + (!showDownloads)];
        break;
    }
    case Part::Page:
        label = showPageDisclosure ? "More options" : "Page Menu";
        break;
    case Part::Close:
        label = "Close tab";
        break;
    case Part::Reload:
        label = "Reload this page";
        break;
    default:
        return;
    }
    if (label.empty()) return;
    float w = std::min(width_, renderer.measureTextWidth(label, 11, regular) + 12);
    Rect box{clampf(mouse_.x, 0, width_ - w), mouse_.y + (editing_ ? 18 : 25), w, 21};
    drawToolTipLabel(c, out, box, label);
}
void BrowserToolbar::draw(ElementContext c, DrawList &out, Renderer &renderer) {
    const auto firstText = out.texts.size();
    if (editing_ && active_ && (hover_.part == Part::Editor || down_.part == Part::Editor)) out.textCursor = true;
    c.mouse = mouse_;
    c.windowActive = active_;
    c.pointerDown = down_.part != Part::Empty;
    c.time = time_;
    if (!active_ && !c.darkMode && tabs[selected].address.empty())
        out.backdropRects.push_back(makeRectCmd(c, {contentLeft_, 0, width_ - contentLeft_, 52}, 0, Vec4::hex(0xf3f3f3)));
    if ((!active_ || showPageDisclosure) && !(c.darkMode && c.blackBackdrop))
        out.backdropRects.push_back(makeRectCmd(c, {contentLeft_, 52, width_ - contentLeft_, .5f}, 0, toolbarInk(c, active_ ? .10f : .115f)));
    Rect cluster{lights.offsetX - 5, lights.offsetY - 5, 2 * lights.spacing + lights.diameter + 10,
                 lights.diameter + 10};
    drawTrafficLights(c, out, lights.offsetX, lights.offsetY, cluster.contains(mouse_) && !menu_.isOpen(), &lights,
                      active_, down_.part == Part::Light && down_ == hover_ ? down_.i : -1, false);
    side_.draw(c, out);
    nav_.draw(c, out);
    extensions.draw(c, out);
    tools_.draw(c, out);
    drawTabs(c, out, renderer);
    if (active_ && addressSlide_.elapsed >= .085f && drawAddressContent && !menu_.isOpen() && !downloads.isOpen()) {
        Rect box = addressPanel();
        if (box.w > 0 && box.h > 0) {
            drawFloatingPanel(c, out, box, panelStyle);
            drawAddressContent(c, out, box);
        }
    }
    downloads.draw(c, out, renderer);
    popupRoom_ = out.popupTarget ? std::max(0.f, out.popupRoom) : 0;
    if (recentMenu_ && menu_.isOpen() && out.popupTarget && menu_.bounds().right() > width_ - 1) {
        DrawList &popup = *out.popupTarget;
        popup.popupFrame = menu_.bounds().inset(-52);
        menu_.draw(c, popup, &renderer);
        for (auto &t : popup.texts)
            t.toolbarCoverage = true;
    } else
        menu_.draw(c, out, &renderer);
    drawToolTip(c, out, renderer);
    for (auto i = firstText; i < out.texts.size(); ++i)
        out.texts[i].toolbarCoverage = active_ || out.texts[i].color.w < .999f;
}

} // namespace lg
