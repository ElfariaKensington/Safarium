#pragma once
#include "settings_ui_state.hpp"

namespace safarium {

// The same persistent control handles input and draws its moving capsule.
// Hit testing stays on the resting frame during a drag.
struct SheetActions {
    lg::GlassButton auxiliary, cancel, primary;

    SheetActions(const char* extra, const char* action) {
        configureGlassCapsuleButton(auxiliary, extra, false, 26.f);
        configureGlassCapsuleButton(cancel, "Cancel", false, 26.f);
        configureGlassCapsuleButton(primary, action, true, 26.f);
        for (auto* button : {&auxiliary, &cancel, &primary}) {
            button->config.fontWeight = lg::FontWeight::Medium;
            button->config.fontSize = 13.f;
            button->config.padX = 0.f;
        }
    }

    void reset() {
        for (auto* button : {&auxiliary, &cancel, &primary}) button->blur();
    }

    bool input(const lg::InputEvent& event) {
        if (event.type == lg::InputEvent::KeyDown) return false;
        bool handled = false;
        for (auto* button : {&auxiliary, &cancel, &primary}) {
            if (!button->input(event)) continue;
            if (event.type == lg::InputEvent::MouseUp) return true;
            handled = true;
        }
        return handled;
    }

    void tick(float dt, bool reduceMotion) {
        for (auto* button : {&auxiliary, &cancel, &primary}) button->tick(dt, reduceMotion);
    }

    bool animating() const {
        // Earlier desktop checkouts rely on the host comparing successive frames.
        auto moving = [](const auto& button) {
            if constexpr (requires { button.needsAnimation(); }) return button.needsAnimation();
            else return false;
        };
        return moving(auxiliary) || moving(cancel) || moving(primary);
    }

    void draw(const lg::ElementContext& ctx, lg::DrawList& out, lg::Rect sheet,
              float extraWidth, float actionWidth, bool enabled = true, bool busy = false) {
        const float y = sheet.bottom() - 44.f;
        primary.frame = {sheet.right() - 20.f - actionWidth, y, actionWidth, 26.f};
        cancel.frame = {primary.frame.x - 88.f, y, 78.f, 26.f};
        auxiliary.frame = {sheet.x + 20.f, y, extraWidth, 26.f};
        auxiliary.setEnabled(!busy && extraWidth > 0.f);
        cancel.setEnabled(!busy);
        primary.setEnabled(!busy && enabled);
        if (extraWidth > 0.f) auxiliary.draw(ctx, out);
        cancel.draw(ctx, out);
        primary.draw(ctx, out);
    }
};

inline void drawBrowserSheet(lg::ModalSheet& sheet, const lg::ElementContext& ctx, lg::DrawList& out) {
    sheet.style.fillColor = ctx.darkMode ? lg::Vec4::hex(0x38383c, .56f) : lg::Vec4::hex(0xffffff, .66f);
    sheet.style.rimHighlightAmount = 0.f;
    sheet.style.hdrRestingRimStrength = 0.f;
    sheet.style.hdrRestingSheenOpacity = 0.f;
    const auto start = out.uiOverlayRects.size();
    sheet.draw(ctx, out);
    // ModalSheet emits the animated full-window dimmer before its content.
    // Reduce its strength without changing the animation or other sheets.
    if (sheet.dimBackdrop && start < out.uiOverlayRects.size()) {
        auto& dimmer = out.uiOverlayRects[start];
        if (dimmer.w == ctx.vpW && dimmer.h == ctx.vpH)
            dimmer.fillColor.w *= ctx.darkMode ? .68f : .40f;
    }
}

} // namespace safarium
