#pragma once
#include "elements.hpp"

namespace safarium {

// Uniform SDR white face tint shared by every neutral Liquid Glass button
// (toolbar pills, popover buttons, downloads close button, settings capsules, and sheets).
inline lg::Vec4 glassButtonWhiteTint(bool darkMode) {
    return lg::Vec4::hex(0xffffff, darkMode ? .14f : .36f);
}

inline void applyGlassButtonWhiteTint(const lg::ElementContext& ctx, lg::DrawList& out,
                                      size_t before, bool overlay = true) {
    auto& layer = overlay ? out.glassOverlay : out.glassMain;
    if (layer.size() > before)
        layer.back().fillColor = glassButtonWhiteTint(ctx.darkMode);
}

inline void configureGlassCapsuleButton(lg::GlassButton& btn, const std::string& title,
                                        bool emphasized = false, float height = 24.f) {
    btn.overlay = true;
    btn.interactiveMotion = true;
    btn.emphasized = emphasized;
    btn.config.label = title;
    btn.config.height = height;
    btn.config.fontWeight = lg::FontWeight::Regular;
    btn.config.glass.variant = emphasized ? lg::GlassVariant::Tinted : lg::GlassVariant::ControlPill;
    if (emphasized) {
        btn.config.glass.tintColor = lg::Vec4::hex(0x007aff);
        btn.config.labelColor = lg::Vec4::hex(0xffffff);
        btn.drawOverlay = {};
    } else {
        btn.drawOverlay = [](const lg::ElementContext& ctx, lg::DrawList& out,
                             lg::Rect visualR, lg::ControlState state) {
            if (!out.glassOverlay.empty())
                out.glassOverlay.back().fillColor = glassButtonWhiteTint(ctx.darkMode);
            if (state.focused) {
                const float radius = visualR.h * 0.5f;
                out.uiOverlayRects.push_back(lg::makeRectCmd(ctx, visualR.inset(-2.f), radius + 2.f, {},
                                                             lg::themeFor(ctx).accentBlue, 2.f));
            }
        };
    }
}

// A drag can disarm the action while its original surface still owns the light.
struct GlassButtonState : lg::ControlState {
    std::optional<lg::Vec2> shine;
};

inline GlassButtonState buttonState(const lg::ElementContext& ctx, lg::Rect r, bool down, bool enabled = true) {
    GlassButtonState state;
    state.enabled = enabled;
    state.hovered = enabled && ctx.windowActive && r.contains(ctx.mouse);
    state.pressed = state.hovered && down;
    return state;
}

// Each input owner retains one press. Use the real event path, including moves
// between draws, and the library's local anchor for the first boundary crossing.
class GlassPress {
    std::optional<lg::Vec2> origin_;
    lg::Vec2 pointer_{};
    lg::Rect bounds_{};
    lg::GlassShineAnchor anchor_;

public:
    void input(const lg::InputEvent& event) {
        using E = lg::InputEvent;
        if (event.type == E::MouseDown) {
            anchor_ = {};
            pointer_ = {event.x, event.y};
            origin_ = pointer_;
        } else if (event.type == E::MouseUp || event.type == E::FocusLost || event.type == E::Cancel ||
                   (event.type == E::KeyDown && event.keyCode == lg::KeyCode::Escape)) {
            origin_.reset();
            anchor_ = {};
        } else if (origin_ && (event.type == E::MouseMove || event.type == E::PointerLeave)) {
            pointer_ = {event.x, event.y};
            if (anchor_.tracking) anchor_.update(bounds_, pointer_);
        }
    }

    // Immediate text fields otherwise start a second press as a drag passes over them.
    lg::ElementContext field(lg::ElementContext ctx, lg::Rect r) const {
        ctx.pointerDown = ctx.pointerDown && origin_ && r.contains(*origin_);
        return ctx;
    }

    GlassButtonState button(const lg::ElementContext& ctx, lg::Rect r, bool owner, bool enabled = true) {
        auto state = buttonState(ctx, r, false, enabled);
        if (!owner || !origin_ || !enabled || !ctx.windowActive) return state;
        if (!anchor_.tracking) {
            if (!r.contains(*origin_)) return state;
            anchor_.update(r, *origin_);
        }
        bounds_ = r;
        anchor_.update(r, pointer_);
        state.pressed = state.hovered;
        state.shine = anchor_.point(r);
        return state;
    }
};

inline void drawGlassButtonFace(const lg::ElementContext& ctx, lg::DrawList& out, lg::Rect r,
                                GlassButtonState state, bool overlay, lg::Vec4 clip = {},
                                lg::Vec4 tint = {}, float opacity = 1.f) {
    if (r.w <= 0 || r.h <= 0 || opacity <= 0) return;
    const bool tinted = tint.w > 0;
    const bool active = state.enabled && ctx.windowActive;
    const auto variant = tinted ? lg::GlassVariant::Tinted : lg::GlassVariant::ControlPill;
    auto face = lg::makeGlassCmd(ctx, r, r.h * .5f, variant, tint, clip,
                                 active && state.hovered, active && (state.pressed || state.shine.has_value()));
    if (active && state.shine) {
        face.pointerX = state.shine->x;
        face.pointerY = state.shine->y;
    }
    lg::applyGlassButtonMaterial(ctx, face, nullptr, tinted);
    if (!tinted) face.fillColor = glassButtonWhiteTint(ctx.darkMode);
    face.transparency = 1.f - opacity * (state.enabled ? 1.f : .5f);
    (overlay ? out.glassOverlay : out.glassMain).push_back(face);
    if (active && state.focused && ctx.showButtonFocusRings) {
        auto& rects = overlay ? out.uiOverlayRects : out.uiMainRects;
        rects.push_back(lg::makeRectCmd(ctx, r.inset(-2.f), r.h * .5f + 2.f, {},
                                       lg::themeFor(ctx).accentBlue, 2.f, {}, 0, 0, clip));
    }
}

inline void drawGlassCapsuleButton(const lg::ElementContext& ctx, lg::DrawList& out, lg::Rect r,
                                   const std::string& title, GlassButtonState state, bool emphasized = false,
                                   bool overlay = true, lg::Vec4 clip = {}) {
    const bool primary = emphasized && state.enabled;
    drawGlassButtonFace(ctx, out, r, state, overlay, clip, primary ? lg::Vec4::hex(0x007aff) : lg::Vec4{});
    auto ink = primary ? lg::Vec4::hex(0xffffff) : lg::themeFor(ctx).textPrimary;
    if (!state.enabled || !ctx.windowActive) ink.w *= .42f;
    else if (state.pressed) ink.w *= .78f;
    lg::putTextCmd(ctx, out, title, r.center().x, r.center().y, 13.f, lg::FontWeight::Regular,
                   ink, 1, overlay ? 2 : 1, clip);
}

} // namespace safarium
