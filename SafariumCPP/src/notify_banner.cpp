#include "notify_banner.hpp"
#include "notify_bell_badge.hpp"
#include "toolbar_menu_style.hpp"

#include <algorithm>
#include <cmath>

namespace safarium {
using namespace lg;
namespace {

// Scaling the toolbar's HSV saturation by 0.6, then setting a fixed brightness,
// is equivalent to blending normalized RGB with white before applying brightness.
Vec4 surfaceColor(Vec4 toolbar, bool dark) {
    const float brightness = dark ? .28f : .94f;
    const float maximum = std::max({toolbar.x, toolbar.y, toolbar.z});
    if (maximum <= 0.0f) return Vec4::rgba(brightness, brightness, brightness);
    auto channel = [&](float value) { return brightness * (.4f + .6f * clampf(value / maximum, 0, 1)); };
    return Vec4::rgba(channel(toolbar.x), channel(toolbar.y), channel(toolbar.z));
}

Vec4 clip(Rect r) { return {r.x, r.y, r.w, r.h}; }
bool contains(Rect r, Vec2 p) { return r.w > 0 && r.h > 0 && r.contains(p); }

std::string limitedLabel(Renderer& renderer, const std::string& text, float width,
                         float size, FontWeight weight) {
    if (width <= 0) return {};
    if (renderer.measureTextWidth(text, size, weight) <= width) return text;
    const std::string ellipsis = "…";
    if (renderer.measureTextWidth(ellipsis, size, weight) > width) return {};
    // Locate the longest complete UTF-8 prefix that fits with the ellipsis.
    size_t end = 0;
    while (end < text.size()) {
        size_t next = end + 1;
        while (next < text.size() && (static_cast<unsigned char>(text[next]) & 0xc0) == 0x80) ++next;
        if (renderer.measureTextWidth(text.substr(0, next) + ellipsis, size, weight) > width) break;
        end = next;
    }
    return text.substr(0, end) + ellipsis;
}
std::string taskSummary(const NotifyMeTask& task) { return task.summary.empty() ? task.prompt : task.summary; }

} // namespace

const NotifyMeTask* NotifyBanner::selected() const {
    auto it = std::find_if(tasks_.begin(), tasks_.end(), [&](const auto& task) { return task.id == selectedId_; });
    return it == tasks_.end() ? nullptr : &*it;
}

void NotifyBanner::clearPress() {
    captured_ = false;
    pressed_ = Button::None;
    pressedId_.clear();
}
void NotifyBanner::closeMenu() {
    menu_.close();
    menuIds_.clear();
}

void NotifyBanner::update(const std::string& url, NotifyMeStore& store) {
    const bool pageChanged = url_ != url || store_ != &store;
    if (pageChanged) {
        url_ = url;
        store_ = &store;
        dismissed_ = false;
        error_.clear();
        clearPress();
        closeMenu();
        bounds_ = {};
    }
    auto current = store.tasksForURL(url);
    const bool changed = current.size() != tasks_.size() || !std::equal(current.begin(), current.end(), tasks_.begin(),
        [](const auto& a, const auto& b) { return a.id == b.id && taskSummary(a) == taskSummary(b); });
    if (changed) closeMenu();
    tasks_ = std::move(current);
    if (tasks_.empty()) {
        selectedId_.clear();
        error_.clear();
        dismissed_ = false;
        clearPress();
        closeMenu();
        return;
    }
    if (!selected()) {
        selectedId_ = tasks_.back().id;
        error_.clear();
    }
}

float NotifyBanner::height() const { return !dismissed_ && selected() ? kHeight : 0; }

void NotifyBanner::show() {
    dismissed_ = false;
    clearPress();
    closeMenu();
}
void NotifyBanner::select(const std::string& id) {
    selectedId_ = id;
    if (store_) update(url_, *store_);
    error_.clear();
    show();
}

NotifyBanner::Button NotifyBanner::hit(Vec2 point) const {
    if (contains(dismissRect_, point)) return Button::Dismiss;
    if (tasks_.size() > 1 && contains(alertsRect_, point)) return Button::Alerts;
    if (contains(editRect_, point)) return Button::Edit;
    if (contains(deleteRect_, point)) return Button::Delete;
    return Button::None;
}

void NotifyBanner::openMenu() {
    if (tasks_.size() <= 1) return;
    std::vector<ContextMenu::Item> items;
    menuIds_.clear();
    for (const auto& task : tasks_) {
        menuIds_.push_back(task.id);
        ContextMenu::Item item{taskSummary(task), int(menuIds_.size())};
        item.checked = task.id == selectedId_;
        items.push_back(std::move(item));
    }
    const float alertMenuW = measureContextMenuWidth(menu_, items, lastRenderer_, 120.f, 280.f);
    menu_.open({alertsRect_.x, alertsRect_.bottom() + 4}, std::move(items), viewportW_, viewportH_, false, alertMenuW);
}

bool NotifyBanner::input(const InputEvent& ev) {
    glassPress_.input(ev);
    using E = InputEvent;
    if (menu_.isOpen()) {
        const int id = menu_.input(ev);
        if (id > 0 && size_t(id) <= menuIds_.size()) {
            const auto taskId = menuIds_[id - 1];
            select(taskId);
        }
        return true;
    }
    if (ev.type == E::Cancel || ev.type == E::FocusLost) {
        clearPress();
        return false;
    }
    if (!height() || bounds_.w <= 0) return false;
    const Vec2 pointer{ev.x, ev.y};
    const auto target = hit(pointer);
    if (ev.type == E::MouseDown && bounds_.contains(pointer)) {
        clearPress();
        captured_ = true;
        pressed_ = target;
        pressedId_ = selectedId_;
        return true;
    }
    if (ev.type == E::MouseUp && captured_) {
        const auto button = pressed_;
        const auto id = pressedId_;
        clearPress();
        if (button != target || button == Button::None) return true;
        if (store_) update(url_, *store_);
        if (id != selectedId_) return true;
        switch (button) {
        case Button::Dismiss:
            dismissed_ = true;
            closeMenu();
            break;
        case Button::Alerts:
            openMenu();
            break;
        case Button::Edit:
            if (onEdit) if (const auto* task = selected()) {
                const auto copy = *task;
                onEdit(copy);
            }
            break;
        case Button::Delete:
            if (store_) {
                const bool removed = store_->removeTask(id);
                update(url_, *store_);
                const bool stillPresent = std::any_of(tasks_.begin(), tasks_.end(), [&](const auto& task) { return task.id == id; });
                if (!removed && stillPresent) error_ = "Unable to delete this alert.";
            }
            break;
        default: break;
        }
        return true;
    }
    return ev.type != E::KeyDown && (captured_ || bounds_.contains(pointer));
}

void NotifyBanner::draw(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc, Rect bounds) {
    lastRenderer_ = &renderer;
    const auto* task = selected();
    if (!height() || !task || bounds.w <= 0) {
        bounds_ = {};
        return;
    }
    bounds.h = kHeight;
    bounds_ = bounds;
    viewportW_ = ctx.vpW;
    viewportH_ = ctx.vpH;
    const auto ink = tc.textPrimary;
    const auto secondary = tc.textSecondary;
    const auto surface = surfaceColor(toolbarColor.value_or(tc.windowBg), ctx.darkMode);
    const auto border = ctx.darkMode ? Vec4::rgba(1,1,1,.10f) : Vec4::rgba(0,0,0,.08f);
    out.uiMainRects.push_back(makeRectCmd(ctx, bounds, 0, surface));
    out.uiMainRects.push_back(makeRectCmd(ctx, {bounds.x, bounds.bottom() - .5f, bounds.w, .5f}, 0, border));
    const auto cy = bounds.center().y;
    dismissRect_ = {bounds.x + 5, cy - 13, 24, 26};
    const bool dismissHover = dismissRect_.contains(ctx.mouse);
    const bool dismissDown = pressed_ == Button::Dismiss && dismissHover;
    putTextCmd(ctx, out, "sf:xmark", dismissRect_.center().x, cy, 10, FontWeight::Semibold,
               dismissDown ? ink : (dismissHover ? lerp4(secondary, ink, 0.45f) : secondary), 1, 1, clip(bounds));
    const Rect bell{dismissRect_.right() + 7, cy - 12.5f, 25, 25};
    drawNotifyMeBellBadge(ctx, out, bell, clip(bounds), false);

    const std::string alerts = std::to_string(tasks_.size()) + " Alerts";
    const float deleteW = renderer.measureTextWidth("Delete", 13, FontWeight::Medium) + 24;
    const float editW = renderer.measureTextWidth("Edit", 13, FontWeight::Medium) + 24;
    const float alertsW = renderer.measureTextWidth(alerts, 12, FontWeight::Regular) + 25;
    deleteRect_ = {bounds.right() - 9 - deleteW, cy - 11.5f, deleteW, 23};
    editRect_ = {deleteRect_.x - 7 - editW, cy - 11.5f, editW, 23};
    alertsRect_ = tasks_.size() > 1 ? Rect{editRect_.x - 7 - alertsW, cy - 11.5f, alertsW, 23} : Rect{};
    auto drawBannerCapsule = [&](Rect r, const char* label, bool prominent, bool down) {
        const bool hov = r.contains(ctx.mouse);
        const bool act = down && hov;
        const Rect scaled = act ? r.inset(r.w * 0.01f, r.h * 0.01f) : r;
        Vec4 fill;
        Vec4 bdr{};
        float stroke = 0.f;
        if (prominent) {
            fill = Vec4::rgba(0.16f, 0.49f, 0.98f, hov ? 0.90f : 1.f);
            if (act) { fill.x *= 0.92f; fill.y *= 0.92f; fill.z *= 0.92f; }
        } else {
            fill = ctx.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, hov ? 0.18f : 0.13f)
                                : Vec4::rgba(0.f, 0.f, 0.f, hov ? 0.10f : 0.068f);
            if (act) fill.w += 0.04f;
            bdr = ctx.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, 0.08f) : Vec4::rgba(0.f, 0.f, 0.f, 0.04f);
            stroke = 0.5f;
        }
        out.uiMainRects.push_back(makeRectCmd(ctx, scaled, scaled.h * 0.5f, fill, bdr, stroke, {}, 0, 0, clip(bounds)));
        putTextCmd(ctx, out, label, scaled.center().x, scaled.center().y, 13.f, FontWeight::Medium,
                   prominent ? Vec4::hex(0xffffff) : ink, 1, 1, clip(bounds));
    };
    drawBannerCapsule(editRect_, "Edit", true, pressed_ == Button::Edit);
    drawBannerCapsule(deleteRect_, "Delete", false, pressed_ == Button::Delete);
    if (alertsRect_.w > 0) {
        auto state = buttonState(ctx, alertsRect_, pressed_ == Button::Alerts);
        state.pressed |= menu_.isOpen();
        drawPopUpButtonBackground(ctx, out, alertsRect_, nullptr, state, clip(bounds), false);
        putTextCmd(ctx, out, alerts, alertsRect_.x + 7, cy, 12, FontWeight::Regular, ink, 0, 1, clip(bounds));
        putTextCmd(ctx, out, "sf:chevron.down", alertsRect_.right() - 10, cy, 8, FontWeight::Semibold, secondary, 1, 1, clip(bounds));
    }

    float x = bell.right() + 7;
    const float end = (alertsRect_.w > 0 ? alertsRect_.x : editRect_.x) - 7;
    const auto summary = taskSummary(*task);
    const std::string activeError = !error_.empty() ? error_
        : !alertError.empty() ? alertError
        : (!deliveryAvailable ? "System notifications unavailable" : std::string{});
    const auto subtitle = !activeError.empty() ? activeError
        : (task->aiDestination ? "AI checks · " : "") + task->schedule.summary();
    const float available = std::max(0.0f, end - x);
    const float fullSummary = renderer.measureTextWidth(summary, 12.5f, FontWeight::Semibold);
    const float summaryWidth = std::min(fullSummary, available);
    const auto shown = limitedLabel(renderer, summary, summaryWidth, 12.5f, FontWeight::Semibold);
    putTextCmd(ctx, out, shown, x, cy, 12.5f, FontWeight::Semibold, ink, 0, 1, clip(bounds));
    x += summaryWidth + 7;
    if (!activeError.empty() && end - x >= 14) {
        putTextCmd(ctx, out, "sf:exclamationmark.circle.fill", x + 5.5f, cy, 11, FontWeight::Regular, tc.systemOrange, 1, 1, clip(bounds));
        x += 18;
    }
    const auto visibleSubtitle = limitedLabel(renderer, subtitle, end - x, 11.5f, FontWeight::Regular);
    putTextCmd(ctx, out, visibleSubtitle, x, cy, 11.5f, FontWeight::Regular, secondary, 0, 1, clip(bounds));

    if (menu_.isOpen()) {
        menu_.tick(std::clamp(ctx.time - lastDrawTime_, 0.f, .05f));
        menu_.draw(contextMenuAppearance(ctx), out, &renderer);
    }
    lastDrawTime_ = ctx.time;
}

} // namespace safarium
