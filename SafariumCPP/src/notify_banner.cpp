#include "notify_banner.hpp"
#include "glass_button_style.hpp"

#include <ctime>

namespace safarium {
using namespace lg;
namespace {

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

void NotifyBanner::update(const std::string& url, const NotifyMeStore& store) {
    const bool pageChanged = url_ != url || store_ != &store;
    if (!pageChanged && storeRevision_ == store.revision()) return;
    const auto* next = store.taskForURL(url);
    if (pageChanged || !next || !task_ || !task_->sameConfiguration(*next)) {
        clearPress();
        bounds_ = {};
    }
    url_ = url;
    store_ = &store;
    storeRevision_ = store.revision();
    if (next) task_ = *next;
    else task_.reset();
}

bool NotifyBanner::input(const InputEvent& ev) {
    using E = InputEvent;
    if (captured_ && ev.type == E::KeyDown && ev.keyCode == KeyCode::Escape) {
        clearPress();
        return true;
    }
    if (ev.type == E::Cancel || ev.type == E::FocusLost) {
        clearPress();
        return false;
    }
    if (!task_ || bounds_.w <= 0) return false;
    const Vec2 pointer{ev.x, ev.y};
    const bool inside = bounds_.contains(pointer);
    // The bell is a status icon. Consume secondary clicks over the entire
    // banner so they cannot open a menu on the page underneath.
    if (ev.type == E::ContextMenu) {
        clearPress();
        return inside;
    }
    if (ev.type == E::MouseDown && inside) {
        captured_ = true;
        editPressed_ = !ev.ctrl && contains(editRect_, pointer);
        return true;
    }
    if (ev.type == E::MouseUp && captured_) {
        // Another window may have replaced the alert since the press.
        if (store_) update(url_, *store_);
        const bool edit = editPressed_ && inside && contains(editRect_, pointer);
        clearPress();
        if (edit && onEdit) onEdit();
        return true;
    }
    return ev.type != E::KeyDown && (captured_ || inside);
}

void NotifyBanner::draw(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc, Rect bounds, GlassPress& press) {
    const auto* task = currentTask();
    if (!task || bounds.w <= 0) {
        bounds_ = {};
        return;
    }
    bounds.h = kHeight;
    bounds_ = bounds;
    // The toolbar owns the backdrop all the way to the bottom of this row.
    const float cy = bounds.center().y;
    editRect_ = {bounds.right() - 72, cy - 15, 60, 30};
    drawGlassCapsuleButton(ctx, out, editRect_, "Edit",
                           press.button(ctx, editRect_, editPressed_), false, false, clip(bounds));

    const Rect bellRect{bounds.x, cy - 16, 31, 32};
    const float x = bounds.x + 33;
    const float available = editRect_.x - x - 10;
    if (available > 0) {
        putTextCmd(ctx, out, "sf:bell", bellRect.center().x, cy, 12, FontWeight::Regular, tc.textSecondary, 1, 1, clip(bounds));
        const auto title = limitedLabel(renderer, "Notify Me: " + taskTitle(*task), available, 13, FontWeight::Medium);
        putTextCmd(ctx, out, title, x, cy - 8, 13, FontWeight::Medium, tc.textPrimary, 0, 1, clip(bounds));
        const auto problem = !alertError.empty() ? alertError
            : !deliveryAvailable ? "System notifications unavailable" : std::string{};
        const auto subtitle = !problem.empty() ? problem : !task->isValid() || !task->active
            ? "No check scheduled" : notifyNextCheckLabel(task->nextCheck, double(std::time(nullptr)));
        const auto detail = limitedLabel(renderer, subtitle, available, 11.5f, FontWeight::Regular);
        putTextCmd(ctx, out, detail, x, cy + 9.5f, 11.5f, FontWeight::Regular,
                   problem.empty() ? tc.textSecondary : tc.systemOrange, 0, 1, clip(bounds));
    }
}

} // namespace safarium
