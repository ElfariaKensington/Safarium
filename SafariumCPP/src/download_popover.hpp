#pragma once
#include "context_menu.hpp"
#include <functional>

namespace lg {

class DownloadPopover {
  public:
    struct Entry {
        std::string name, detail;
        float progress = 1.0f;
        bool paused = false;
        std::string symbol = "lg:file.sheet";
        std::string path;
        std::function<void(bool)> setPaused;
    };

    GlassStyleOverride glassStyle;
    std::vector<Entry> entries;
    std::function<void(int index, const std::string &action)> onAction;

    bool isOpen() const { return open_; }
    void toggle() {
        if (open_)
            close();
        else {
            open_ = true;
            selected_ = -1;
            hovered_ = -1;
            scroll_ = 0.0f;
        }
    }
    void close() {
        open_ = false;
        menu_.close();
        menuRow_ = -1;
        pressed_ = -1;
        hovered_ = -1;
    }
    void layout(Vec2 anchor, float vpW, float vpH) {
        if (viewport_.x != vpW || viewport_.y != vpH) {
            menu_.close();
            pressed_ = -1;
        }
        anchor_ = anchor;
        viewport_ = {std::max(0.0f, vpW), std::max(0.0f, vpH)};
        scroll_ = clampf(scroll_, 0.0f, maxScroll());
    }

    bool input(const InputEvent &ev) {
        if (!open_) return false;
        if (ev.type == InputEvent::FocusLost || ev.type == InputEvent::Cancel) {
            close();
            return true;
        }
        if (menu_.isOpen()) {
            int id = menu_.input(ev);
            if (id > 0) perform(menuRow_, id);
            return true;
        }
        Vec2 point{ev.x, ev.y};
        Rect box = frame();
        bool inside = box.contains(point);
        switch (ev.type) {
        case InputEvent::MouseMove:
            hovered_ = hit(point);
            return true;
        case InputEvent::PointerLeave:
            hovered_ = -1;
            return true;
        case InputEvent::ContextMenu: {
            if (!inside) {
                close();
                return true;
            }
            int index = rowAt(point);
            if (valid(index)) {
                selected_ = menuRow_ = index;
                const auto &e = entries[index];
                std::vector<ContextMenu::Item> items;
                if (complete(e))
                    items = {{"Show in Folder", Reveal}, {"Open", Open}, {"", 0}, {"Remove From List", Remove}};
                else
                    items = {{e.paused ? "Resume" : "Pause", TogglePause}, {"", 0}, {"Remove From List", Remove}};
                menu_.open(point, std::move(items), viewport_.x, viewport_.y);
            }
            return true;
        }
        case InputEvent::MiddleMouseDown:
            if (!inside) close();
            return true;
        case InputEvent::MiddleMouseUp:
            return true;
        case InputEvent::MouseDown:
            if (!inside) {
                close();
                return true;
            }
            hovered_ = pressed_ = hit(point);
            if (pressed_ != ClearHit) selected_ = rowAt(point);
            return true;
        case InputEvent::MouseUp: {
            int target = hit(point);
            if (target == pressed_) {
                if (target == ClearHit)
                    clearCompleted();
                else if (target >= ButtonBase)
                    perform(target - ButtonBase, complete(entries[target - ButtonBase]) ? Reveal : TogglePause);
                else if (valid(target) && ev.clickCount >= 2 && complete(entries[target]))
                    perform(target, Open);
            }
            pressed_ = -1;
            return true;
        }
        case InputEvent::Scroll:
            if (inside) {
                scroll_ = clampf(scroll_ - ev.dy, 0.0f, maxScroll());
                hovered_ = -1;
            }
            return true;
        case InputEvent::KeyDown:
            return keyInput(ev.keyCode);
        default:
            return false;
        }
    }

    void tick(float dt) {
        if (dt <= 0.0f) return;
        // The system panel starts at the tip and grows through full width,
        // with a small overshoot. Preserve velocity on a quick reversal.
        reveal_.target = open_ ? 1.f : 0.f;
        reveal_.response = open_ ? .31f : .32f;
        reveal_.dampingRatio = open_ ? .74f : .89f;
        int steps = std::clamp(int(std::ceil(dt * 240)), 1, 12);
        for (int i = 0; i < steps; ++i)
            reveal_.step(dt / steps);
        clearPress_.target = open_ && hovered_ == ClearHit && pressed_ == ClearHit ? 1.f : 0.f;
        clearPress_.step(dt);
        menu_.tick(dt);
    }

    void draw(const ElementContext &ctx, DrawList &parent, Renderer &) {
        // Reuse the same geometry for hit testing and drawing, including when
        // the window moves to a display with less room beside the anchor.
        rightRoom_ = parent.popupTarget ? std::max(0.f, parent.popupRoom) : 0.f;
        float progress = clampf(reveal_.value, 0.0f, 1.1f);
        if (std::abs(progress - 1.f) < .001f) progress = 1;
        if (progress <= 0.02f || viewport_.x <= 0.0f || viewport_.y <= 0.0f) return;
        DrawList local;
        Rect box = frame();
        bool detached = rightRoom_ > 0 && box.right() > viewport_.x - 13;
        DrawList &out = detached ? *parent.popupTarget : parent;
        if (detached) {
            // Leave space for the animated silhouette and shadow.
            auto area = box.inset(-56);
            if (menu_.isOpen()) {
                Rect menu = menu_.bounds();
                float x = std::min(area.x, menu.x - 32);
                float y = std::min(area.y, menu.y - 32);
                area = {x, y, std::max(area.right(), menu.right() + 32) - x,
                        std::max(area.bottom(), menu.bottom() + 32) - y};
            }
            out.popupFrame = {std::floor(area.x), std::floor(area.y), std::ceil(area.w), std::ceil(area.h)};
        }
        Vec2 beak{clampf(anchor_.x, box.x + 22.0f, std::max(box.x + 22.0f, box.right() - 22.0f)), anchor_.y};
        auto xf = drawFloatingPopover(ctx, local, box, beak, progress, glassStyle);
        ThemeColors theme = makeThemeColors(ctx.darkMode);
        theme.textPrimary.w = .72f;
        drawPopoverText(ctx, local, xf, "Downloads", box.center().x, box.y + 20.0f, 13.0f, FontWeight::Regular,
                        theme.textPrimary, 1);
        Rect clear = clearRect();
        bool canClear = std::any_of(entries.begin(), entries.end(), complete);
        if (clear.w > 0 && progress > .05f) {
            float hover = canClear && hovered_ == ClearHit ? 1.f : 0.f;
            float press = canClear ? clampf(clearPress_.value, 0, 1) : 0;
            drawGlassCloseButton(ctx, local, clear, canClear, hover > 0, press, xf);
        }
        Rect body = bodyRect();
        Rect scaledBody = xf.rect(body);
        Vec4 bodyClip{scaledBody.x, scaledBody.y, scaledBody.w, scaledBody.h};
        if (body.h > 0.0f && body.w > 0.0f) {
            if (entries.empty())
                drawPopoverText(ctx, local, xf, "No Downloads", box.center().x, box.y + 72.0f, 13.0f,
                                FontWeight::Regular, theme.textSecondary, 1, bodyClip);
            for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
                Rect row = rowRect(i);
                if (row.bottom() <= body.y || row.y >= body.bottom()) continue;
                const auto &entry = entries[i];
                bool selected = selected_ == i;
                if (selected)
                    drawPopoverRect(ctx, local, xf, row.inset(6.0f, 2.0f), 8.0f,
                                    Vec4::hex(ctx.darkMode ? 0x0a84ff : 0x007aff), bodyClip);
                if (i > 0)
                    drawPopoverRect(ctx, local, xf, {box.x + 68.0f, row.y, std::max(0.0f, box.w - 92.0f), 0.5f}, 0,
                                    theme.separator, bodyClip);
                if (entry.symbol == "lg:file.sheet") {
                    drawFileIcon(ctx, local, {box.x + 44, row.center().y + .5f}, xf, bodyClip);
                } else {
                    drawPopoverText(ctx, local, xf, entry.symbol, box.x + 44.0f, row.center().y, 26.0f,
                                    FontWeight::Regular, Vec4::hex(0x2866C4), 1, bodyClip);
                }
                float start = box.x + 68.0f;
                float end = buttonRect(i).x - 9.0f;
                if (end > start) {
                    Rect labelBounds = xf.rect({start, body.y, end - start, body.h});
                    Vec4 labelClip{labelBounds.x, labelBounds.y, labelBounds.w, labelBounds.h};
                    drawPopoverText(ctx, local, xf, entry.name, start - 2, row.center().y - 7.0f, 13.0f,
                                    FontWeight::Regular, selected ? Vec4::hex(0xffffff) : theme.textPrimary, 0,
                                    labelClip);
                    drawPopoverText(ctx, local, xf, entry.paused && !complete(entry) ? "Paused" : entry.detail,
                                    start - 2, row.center().y + 8.5f, 11.0f, FontWeight::Medium,
                                    selected ? Vec4::hex(0xffffff, .84f) : theme.textSecondary, 0, labelClip);
                    if (!complete(entry)) {
                        drawProgressTrack(ctx, local, {start, row.center().y + 19, end - start, 2}, entry.progress,
                                          selected, xf, bodyClip);
                    }
                }
                Rect button = buttonRect(i);
                Vec2 center = button.center() + Vec2{.25f, .5f};
                const char *symbol =
                    complete(entry) ? "sf:magnifyingglass" : (entry.paused ? "sf:play.fill" : "sf:pause.fill");
                drawRoundAction(ctx, local, center, symbol, selected,
                                pressed_ == ButtonBase + i && pressed_ == hovered_, xf, bodyClip);
            }
        }
        // A menu must sample the popover, including its labels, in the underlying main tier.
        if (menu_.isOpen()) {
            out.glassMain.insert(out.glassMain.end(), local.glassOverlay.begin(), local.glassOverlay.end());
            out.uiMainRects.insert(out.uiMainRects.end(), local.uiOverlayRects.begin(), local.uiOverlayRects.end());
            for (auto &t : local.texts)
                t.tier = 1;
        } else {
            out.glassOverlay.insert(out.glassOverlay.end(), local.glassOverlay.begin(), local.glassOverlay.end());
            out.uiOverlayRects.insert(out.uiOverlayRects.end(), local.uiOverlayRects.begin(),
                                      local.uiOverlayRects.end());
        }
        out.texts.insert(out.texts.end(), local.texts.begin(), local.texts.end());
        menu_.draw(ctx, out);
        if (detached)
            for (auto &text : out.texts)
                text.toolbarCoverage = true;
    }

  private:
    enum Action { Reveal = 1, TogglePause, Remove, Open };
    static constexpr int ClearHit = -2;
    static constexpr int ButtonBase = 1000000;
    bool open_ = false;
    Spring1D clearPress_{0, .15f, .78f};
    Spring1D reveal_{0.0f, 0.27f, 0.56f};
    Vec2 anchor_, viewport_;
    int selected_ = -1, hovered_ = -1, pressed_ = -1, menuRow_ = -1;
    float scroll_ = 0.0f, rightRoom_ = 0;
    ContextMenu menu_;

    static bool complete(const Entry &entry) { return entry.progress >= 1.0f; }
    bool valid(int index) const { return index >= 0 && index < static_cast<int>(entries.size()); }
    Rect frame() const {
        float width = std::min(320.0f, std::max(0.0f, viewport_.x - 12.0f));
        float y = clampf(anchor_.y + 11.0f, 0.0f, viewport_.y);
        float height =
            std::min(55.0f + 54.0f * std::max<size_t>(1, entries.size()), std::max(0.0f, viewport_.y - y - 8.0f));
        float right = clampf(anchor_.x + width * 0.5f, width, std::max(width, viewport_.x + rightRoom_ - 13.0f));
        return {right - width, y, width, height};
    }
    Rect clearRect() const {
        Rect box = frame();
        if (box.w < 112 || box.h < 35) return {};
        return {box.right() - 35, box.y + 11, 24, 24};
    }
    Rect bodyRect() const {
        Rect box = frame();
        return {box.x, box.y + 45.0f, box.w, std::max(0.0f, box.h - 55.0f)};
    }
    Rect rowRect(int index) const {
        Rect body = bodyRect();
        return {body.x, body.y + 54.0f * index - scroll_, body.w, 54.0f};
    }
    Rect buttonRect(int index) const {
        Rect row = rowRect(index);
        return {row.right() - 57.0f, row.center().y - 12.0f, 24.0f, 24.0f};
    }
    float maxScroll() const { return std::max(0.0f, 54.0f * entries.size() - bodyRect().h); }
    int rowAt(Vec2 p) const {
        Rect body = bodyRect();
        if (!body.contains(p)) return -1;
        int index = static_cast<int>((p.y - body.y + scroll_) / 54.0f);
        return valid(index) ? index : -1;
    }
    int hit(Vec2 point) const {
        Rect clear = clearRect();
        if (clear.w > 0 && (point - clear.center()).lenSq() <= 144 &&
            std::any_of(entries.begin(), entries.end(), complete))
            return ClearHit;
        int index = rowAt(point);
        if (valid(index) && buttonRect(index).contains(point)) return ButtonBase + index;
        return index;
    }
    void notify(int index, const std::string &action) {
        if (onAction) onAction(index, action);
    }
    void perform(int index, int action) {
        if (!valid(index)) return;
        switch (action) {
        case Reveal:
            notify(index, "reveal");
            break;
        case Open:
            notify(index, "open");
            break;
        case TogglePause:
            if (!complete(entries[index])) {
                auto control = entries[index].setPaused;
                if (control) control(!entries[index].paused);
            }
            break;
        case Remove:
            notify(index, "remove");
            entries.erase(entries.begin() + index);
            selected_ = hovered_ = -1;
            break;
        }
        scroll_ = clampf(scroll_, 0.0f, maxScroll());
    }
    void clearCompleted() {
        for (int i = static_cast<int>(entries.size()) - 1; i >= 0; --i) {
            if (complete(entries[i])) perform(i, Remove);
        }
        selected_ = hovered_ = -1;
        scroll_ = clampf(scroll_, 0.0f, maxScroll());
    }
    void select(int index) {
        if (!valid(index)) return;
        selected_ = index;
        float top = 54.0f * index;
        if (top < scroll_)
            scroll_ = top;
        else if (top + 54.0f > scroll_ + bodyRect().h)
            scroll_ = top + 54.0f - bodyRect().h;
        scroll_ = clampf(scroll_, 0.0f, maxScroll());
    }
    bool keyInput(uint32_t code) {
        int count = static_cast<int>(entries.size());
        switch (code) {
        case KeyCode::Escape:
            close();
            return true;
        case KeyCode::DownArrow:
            if (count > 0) select(std::min(count - 1, selected_ + 1));
            return true;
        case KeyCode::UpArrow:
            if (count > 0) select(selected_ < 0 ? count - 1 : std::max(0, selected_ - 1));
            return true;
        case KeyCode::Home:
            select(0);
            return true;
        case KeyCode::End:
            select(count - 1);
            return true;
        case KeyCode::Return:
        case KeyCode::KeypadEnter:
            if (valid(selected_)) perform(selected_, complete(entries[selected_]) ? Reveal : TogglePause);
            return true;
        case KeyCode::Backspace:
        case KeyCode::ForwardDelete:
            if (valid(selected_)) perform(selected_, Remove);
            return true;
        default:
            return true;
        }
    }
};

} // namespace lg
