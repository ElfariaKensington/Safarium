#include "notify_banner.hpp"
#include "glass_button_style.hpp"
#include "toolbar_menu_style.hpp"

#include <algorithm>
#include <ctime>

namespace safarium {
using namespace lg;
namespace {

constexpr int hideAction = 1, deleteAction = 2, firstAlert = 3;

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
std::string taskTitle(const NotifyMeTask& task) {
    auto title = task.prompt.empty() ? task.summary : task.prompt;
    for (auto& ch : title) if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
    return title;
}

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
    if (!pageChanged && storeRevision_ == store.revision()) return;
    storeRevision_ = store.revision();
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
        [](const auto& a, const auto& b) { return a.id == b.id && taskTitle(a) == taskTitle(b); });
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
        selectedId_ = tasks_.front().id;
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
    if (contains(bellRect_, point)) return Button::Bell;
    if (contains(editRect_, point)) return Button::Edit;
    return Button::None;
}

void NotifyBanner::openMenu() {
    std::vector<ContextMenu::Item> items;
    menuIds_.clear();
    if (tasks_.size() > 1) {
        for (const auto& task : tasks_) {
            ContextMenu::Item item{taskTitle(task), firstAlert + int(menuIds_.size())};
            item.checked = task.id == selectedId_;
            items.push_back(std::move(item));
            menuIds_.push_back(task.id);
        }
        items.emplace_back();
    }
    items.push_back({"Hide Banner", hideAction, true, {}, "sf:eye.slash"});
    items.push_back({"Delete", deleteAction, true, {}, "sf:trash"});
    const float width = measureContextMenuWidth(menu_, items, lastRenderer_, 155.f, 320.f);
    menu_.open({bellRect_.x, bellRect_.bottom() + 4},
               std::move(items), viewportW_, viewportH_, false, width);
}

bool NotifyBanner::input(const InputEvent& ev) {
    using E = InputEvent;
    if (menu_.isOpen()) {
        const int id = menu_.input(ev);
        if (id == hideAction) {
            dismissed_ = true;
            closeMenu();
        } else if (id == deleteAction && store_) {
            if (!store_->removeTask(selectedId_)) error_ = "Unable to delete this alert.";
            update(url_, *store_);
        } else if (id >= firstAlert && size_t(id - firstAlert) < menuIds_.size()) {
            const auto taskId = menuIds_[id - firstAlert];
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
    if (ev.type == E::ContextMenu && bounds_.contains(pointer)) {
        clearPress();
        openMenu();
        return true;
    }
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
        case Button::Bell:
            openMenu();
            break;
        case Button::Edit:
            if (onEdit) if (const auto* task = selected()) {
                const auto copy = *task;
                onEdit(copy);
            }
            break;
        default: break;
        }
        return true;
    }
    return ev.type != E::KeyDown && (captured_ || bounds_.contains(pointer));
}

void NotifyBanner::draw(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc, Rect bounds, GlassPress& press) {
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
    // The toolbar owns the backdrop all the way to the bottom of this row.
    const float cy = bounds.center().y;
    editRect_ = {bounds.right() - 72, cy - 15, 60, 30};
    drawGlassCapsuleButton(ctx, out, editRect_, "Edit",
                           press.button(ctx, editRect_, pressed_ == Button::Edit), false, false, clip(bounds));

    bellRect_ = {bounds.x, cy - 16, 31, 32};
    const float x = bounds.x + 33;
    const float available = editRect_.x - x - 10;
    if (available > 0) {
        putTextCmd(ctx, out, "sf:bell", bellRect_.center().x, cy, 12, FontWeight::Regular, tc.textSecondary, 1, 1, clip(bounds));
        const auto title = limitedLabel(renderer, "Notify Me: " + taskTitle(*task), available, 13, FontWeight::Medium);
        putTextCmd(ctx, out, title, x, cy - 8, 13, FontWeight::Medium, tc.textPrimary, 0, 1, clip(bounds));
        const auto problem = !error_.empty() ? error_ : !alertError.empty() ? alertError
            : !deliveryAvailable ? "System notifications unavailable" : std::string{};
        const auto subtitle = !problem.empty() ? problem : !task->isValid() || !task->active
            ? "No check scheduled" : notifyNextCheckLabel(task->nextCheck, double(std::time(nullptr)));
        const auto detail = limitedLabel(renderer, subtitle, available, 11.5f, FontWeight::Regular);
        putTextCmd(ctx, out, detail, x, cy + 9.5f, 11.5f, FontWeight::Regular,
                   problem.empty() ? tc.textSecondary : tc.systemOrange, 0, 1, clip(bounds));
    }

    if (menu_.isOpen()) {
        menu_.tick(std::clamp(ctx.time - lastDrawTime_, 0.f, .05f));
        menu_.draw(contextMenuAppearance(ctx), out, &renderer);
    }
    lastDrawTime_ = ctx.time;
}

} // namespace safarium
