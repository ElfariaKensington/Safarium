#pragma once

#include "context_menu.hpp"
#include <functional>
#include <memory>

namespace safarium {

struct ReaderMenuButtonState {
    bool pressed = false;
    lg::Vec2 pointer{-1000.f, -1000.f};

    void reset() {
        pressed = false;
        pointer = {-1000.f, -1000.f};
    }
};

inline lg::Rect readerMenuButtonRect(lg::Rect rowRect) {
    return rowRect.inset(2.f, 4.f);
}

inline lg::Vec4 readerMenuButtonFill(bool darkMode, bool isPressed) {
    lg::Vec4 fill = darkMode ? lg::Vec4::hex(0x0a84ff) : lg::Vec4::hex(0x2278ff);
    if (isPressed) fill = lg::lerp4(fill, lg::Vec4::hex(0x000000, 1.f), 0.22f);
    return fill;
}

inline lg::Vec4 readerMenuButtonInk(bool isPressed) {
    return lg::Vec4::hex(0xffffff, isPressed ? 0.88f : 1.0f);
}

inline void configureReaderMenuItem(
    lg::ContextMenu::Item& item,
    bool readerActive,
    bool readerAvailable,
    bool visible,
    std::shared_ptr<ReaderMenuButtonState> state,
    std::function<void()> onActivate)
{
    if (!state) state = std::make_shared<ReaderMenuButtonState>();
    state->reset();

    item.label = readerActive ? "Hide Reader" : "Show Reader";
    item.hidden = !visible;
    item.enabled = readerAvailable;
    item.prominent = false;
    item.picker = true; // Suppress ContextMenu's outer row highlight behind customContent
    item.height = 42.f;

    item.onInput = [state, onActivate = std::move(onActivate)](const lg::InputEvent& ev, lg::Rect r) -> bool {
        const lg::Rect btn = readerMenuButtonRect(r);
        switch (ev.type) {
        case lg::InputEvent::MouseDown:
            if (!btn.contains({ev.x, ev.y})) return true;
            state->pressed = true;
            state->pointer = {ev.x, ev.y};
            return true;
        case lg::InputEvent::MouseMove:
            state->pointer = {ev.x, ev.y};
            return state->pressed;
        case lg::InputEvent::Cancel:
        case lg::InputEvent::FocusLost:
            state->reset();
            return true;
        case lg::InputEvent::MouseUp: {
            const bool activate = state->pressed && btn.contains({ev.x, ev.y});
            state->reset();
            if (activate && onActivate) onActivate();
            return true;
        }
        case lg::InputEvent::KeyDown:
            return false;
        default:
            return false;
        }
    };

    item.customContent = [readerActive, state](const lg::ContextMenu::RowContext& row) {
        const auto& c = row.context;
        const lg::Rect btn = readerMenuButtonRect(row.rect);
        const bool isPressed = row.item.enabled && state->pressed && btn.contains(state->pointer);
        const lg::Vec4 fill = readerMenuButtonFill(c.darkMode, isPressed);
        lg::drawPopoverRect(c, row.drawList, row.transform, btn, 10.f, fill, row.clip);
        const lg::Vec4 ink = readerMenuButtonInk(isPressed);
        const float cy = btn.center().y;
        const float textW = float(row.item.label.size()) * 7.6f;
        const float iconW = 14.f;
        const float gap = 7.f;
        const float totalW = iconW + gap + textW;
        const float startX = btn.center().x - totalW * 0.5f;
        const float gx = startX + iconW * 0.5f;
        // Filled white document icon (+ diagonal slash for Hide Reader) matching Safari.
        lg::drawPopoverRect(c, row.drawList, row.transform, {gx - 5.2f, cy - 6.4f, 10.4f, 12.8f}, 2.f, ink, row.clip);
        lg::drawPopoverRect(c, row.drawList, row.transform, {gx - 3.0f, cy - 3.2f, 6.0f, 1.1f}, 0.5f, fill, row.clip);
        lg::drawPopoverRect(c, row.drawList, row.transform, {gx - 3.0f, cy - 0.8f, 6.0f, 1.1f}, 0.5f, fill, row.clip);
        lg::drawPopoverRect(c, row.drawList, row.transform, {gx - 3.0f, cy + 1.6f, 3.3f, 1.1f}, 0.5f, fill, row.clip);
        if (readerActive) {
            for (int k = 0; k <= 8; ++k) {
                const float t = float(k) / 8.f;
                const float sx = gx - 5.6f + t * 11.2f;
                const float sy = cy - 5.8f + t * 11.6f;
                lg::drawPopoverRect(c, row.drawList, row.transform, {sx - 1.15f, sy - 1.15f, 2.3f, 2.3f}, 1.15f, fill, row.clip);
                lg::drawPopoverRect(c, row.drawList, row.transform, {sx - 0.65f, sy - 0.65f, 1.3f, 1.3f}, 0.65f, ink, row.clip);
            }
        }
        lg::drawPopoverText(c, row.drawList, row.transform, row.item.label,
                            startX + iconW + gap, cy, 14.f, lg::FontWeight::Semibold, ink, 0, row.clip);
    };
}

} // namespace safarium
