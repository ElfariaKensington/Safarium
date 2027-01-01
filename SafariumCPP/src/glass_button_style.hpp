#pragma once
#include "elements.hpp"
#include <algorithm>
#include <vector>

namespace safarium {

// A perpendicular pull is a tear-off, not a brief reorder on the way
// out. Wait for the edge before picking it up. Require a deliberate
// return inside the source strip before bringing the reorder glass back.
inline bool startsTabDrag(lg::Rect strip, lg::Vec2 start, lg::Vec2 point, bool vertical, bool single) {
    const auto delta = point - start;
    if (delta.lenSq() <= 25.f) return false;
    if (single || !strip.contains(point)) return true;
    return vertical ? std::abs(delta.y) >= std::abs(delta.x) : std::abs(delta.x) >= std::abs(delta.y);
}

inline bool tabOutsideStrip(lg::Rect strip, lg::Vec2 point, bool detached) {
    return !(detached ? strip.inset(4.f) : strip).contains(point);
}

// Keep the lift in height and artwork, without widening the tab beyond
// its peers. The enclosing transform applies the scale to the whole face.
inline lg::Rect tabLiftBounds(lg::Rect rect, float scale) {
    return rect.inset((rect.w - rect.w / scale) * .5f, 0.f);
}

// The selection surface and the labels share a drawing layer after release.
// Keep a neighboring label on the exposed side as the selection crosses it.
inline lg::Rect exposedTabClip(lg::Rect tab, lg::Rect front, bool vertical = false) {
    if (front.w <= 0 || front.h <= 0 || tab.right() <= front.x || tab.x >= front.right() ||
        tab.bottom() <= front.y || tab.y >= front.bottom()) return {};
    if (vertical) {
        if (tab.center().y < front.center().y) tab.h = front.y - tab.y;
        else {
            tab.h = tab.bottom() - front.bottom();
            tab.y = front.bottom();
        }
    } else {
        if (tab.center().x < front.center().x) tab.w = front.x - tab.x;
        else {
            tab.w = tab.right() - front.right();
            tab.x = front.right();
        }
    }
    // A zero-size clip means unrestricted drawing.
    return tab.w > 0 && tab.h > 0 ? tab : lg::Rect{-2, -2, 1, 1};
}

// Scale the entire control and its artwork together. Layout and drag targets
// stay in logical points even while the glass is lifted.
class GlassDragLift {
    lg::Animated<float> amount_{0.f};
    // A second pickup can happen while earlier tabs are still crossing.
    // Keep returns in front-to-back order for painting and hit testing.
    struct Landing {
        int index;
        lg::Animated<float> amount;
    };
    std::vector<Landing> landings_;
public:
    void reset() { landings_.clear(); amount_.snap(0.f); }
    void begin(bool reduced, int index = -1) {
        if (reduced) return reset();
        amount_.snap(0.f);
        for (auto it = landings_.begin(); it != landings_.end(); ++it) {
            if (it->index != index) continue;
            amount_.snap(it->amount.value());
            landings_.erase(it);
            break;
        }
        amount_.animateTo(1.f, {.14f, lg::Animation::timingCurve(0, 0, .58f, 1)});
    }
    void land(int index, int from = -1) {
        if (from >= 0) {
            for (auto& other : landings_) {
                if (from < other.index && other.index <= index) --other.index;
                else if (index <= other.index && other.index < from) ++other.index;
            }
        }
        amount_.animateTo(0.f, {.16f, lg::Animation::timingCurve(.22f, 1, .36f, 1)});
        landings_.insert(landings_.begin(), {index, amount_});
        amount_.snap(0.f);
    }
    void tick(float dt, bool moving = false) {
        amount_.tick(dt);
        for (auto& tab : landings_) tab.amount.tick(dt);
        // The lift can finish before the horizontal reflow.
        if (!moving && !settling()) landings_.clear();
    }
    float progress() const { return amount_.value(); }
    float scale() const { return 1.f + .12f * progress(); }
    float landingProgress(int index) const {
        for (const auto& tab : landings_)
            if (tab.index == index) return tab.amount.value();
        return 0.f;
    }
    float landingScale(int index) const { return 1.f + .12f * landingProgress(index); }
    bool settling() const {
        for (const auto& tab : landings_) if (tab.amount.running()) return true;
        return false;
    }
    int landingWhere(auto matches, int fallback) const {
        for (const auto& tab : landings_) if (matches(tab.index)) return tab.index;
        return landings_.empty() && fallback >= 0 && matches(fallback) ? fallback : -1;
    }
    lg::Rect landingClip(int index, lg::Rect slot, auto frame, int fallback, bool vertical = false) const {
        if (landings_.empty() && fallback >= 0 && index != fallback)
            return exposedTabClip(slot, frame(fallback), vertical);
        lg::Rect clip{};
        for (const auto& tab : landings_) {
            if (tab.index == index) break;
            const auto side = exposedTabClip(clip.w > 0 ? clip : slot, frame(tab.index), vertical);
            if (side.w > 0) clip = side;
        }
        return clip;
    }
};

// Uniform SDR white face tint shared by every neutral Liquid Glass button
// (toolbar pills, popover buttons, downloads close button, settings capsules, and sheets).
inline lg::Vec4 glassButtonWhiteTint(bool darkMode) {
    return lg::Vec4::hex(0xffffff, darkMode ? .095f : .36f);
}

// Richer, slightly glassy translucent Safari dark-mode active tab pill surface (shared across
// compact, separate, and vertical tab layouts on all platforms).
inline lg::GlassStyleOverride darkTabSelectionStyle(const lg::ElementContext& ctx) {
    lg::GlassStyleOverride style;
    if (ctx.darkMode && !ctx.custom) {
        style.fillColor = lg::Vec4::hex(0x3a3a3e, .28f);
        style.faceBlack = .04f;
        style.faceWhite = .86f;
        style.maxLuma = .48f;
        style.rimHighlightAmount = .34f * ctx.optRim;
    }
    return style;
}

inline constexpr float kSafariAddressFocusRingAlphaDark = .50f;
inline constexpr float kSafariAddressFocusRingAlphaLight = .48f;

// Safari-calibrated outside capsule focus ring across all platforms (uses
// LiquidGlassCPP shader mode 11 on Metal, D3D11, and OpenGL).
inline void drawSafariAddressFocusRing(const lg::ElementContext& ctx, lg::DrawList& out,
                                       lg::Rect pill, float amount = 1.f) {
    if (amount <= .001f) return;
    const float f = lg::clampf(amount, 0.f, 1.f);
    const lg::Rect ring = pill.inset(-2.5f * (1.f - f));
    const float alpha = ctx.darkMode ? kSafariAddressFocusRingAlphaDark : kSafariAddressFocusRingAlphaLight;
    lg::Vec4 ink = ctx.darkMode ? lg::Vec4::hex(0x2eaaff, alpha) : lg::Vec4::hex(0x0067f4, alpha);
    if (ctx.custom && ctx.custom->theme.accentColor) {
        ink = *ctx.custom->theme.accentColor;
        ink.w = alpha;
    }
    ink.w *= f;
    out.uiMainRects.push_back(lg::makeRectCmd(ctx, ring, ring.h * .5f, ink, {}, 0, {}, 0, 0, {}, 11));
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

inline void configureDestructiveGlassCapsuleButton(lg::GlassButton& button, const std::string& title,
                                                   float height = 24.f) {
    configureGlassCapsuleButton(button, title, false, height);
    button.config.labelColor = lg::Vec4::hex(0xff3b30);
    button.config.glass.variant = lg::GlassVariant::Tinted;
    button.config.glass.tintColor = lg::Vec4::hex(0xff3b30, .20f);
    button.drawOverlay = {};
}

// A drag can disarm the action while its original surface still owns the light.
struct GlassButtonState : lg::ControlState {
    lg::GlassShineAnchor shine;
    lg::Vec2 offset{};
};

inline GlassButtonState buttonState(const lg::ElementContext& ctx, lg::Rect r, bool down, bool enabled = true) {
    GlassButtonState state;
    state.enabled = enabled;
    state.hovered = enabled && ctx.windowActive && r.contains(ctx.mouse);
    state.pressed = state.hovered && down;
    return state;
}

// Each input owner retains one press. Use the real event path, including moves
// between draws, and project the local anchor onto the final glass contour.
class GlassPress {
    std::optional<lg::Vec2> origin_;
    lg::Vec2 pointer_{};
    lg::Rect bounds_{};
    lg::GlassShineAnchor anchor_;
    lg::GlassInteractionState motion_;
    float lastTime_ = -1.f;
    bool releasing_ = false;

    static bool sameRect(lg::Rect a, lg::Rect b) {
        return std::abs(a.x - b.x) < 1.f && std::abs(a.y - b.y) < 1.f &&
               std::abs(a.w - b.w) < 1.f && std::abs(a.h - b.h) < 1.f;
    }

public:
    bool animating() const { return !origin_ && (releasing_ || motion_.moving()); }

    void input(const lg::InputEvent& event) {
        using E = lg::InputEvent;
        if (event.type == E::MouseDown) {
            anchor_ = {};
            pointer_ = {event.x, event.y};
            origin_ = pointer_;
            releasing_ = false;
            motion_.onPointerDown(pointer_);
        } else if (event.type == E::MouseUp || event.type == E::FocusLost || event.type == E::Cancel ||
                   (event.type == E::KeyDown && event.keyCode == lg::KeyCode::Escape)) {
            if (motion_.captured) {
                motion_.onPointerUp(pointer_, bounds_.contains(pointer_), bounds_);
                // Update spring targets immediately so releasing_ stays true even after a stationary hold.
                motion_.step(0.f, true);
                releasing_ = motion_.moving();
            }
            origin_.reset();
            anchor_ = {};
        } else if (origin_ && (event.type == E::MouseMove || event.type == E::PointerLeave)) {
            pointer_ = {event.x, event.y};
            if (anchor_.tracking) {
                anchor_.update(bounds_, pointer_);
                motion_.onPointerMove(pointer_, bounds_.contains(pointer_), bounds_);
            }
        }
    }

    // Immediate text fields otherwise start a second press as a drag passes over them.
    lg::ElementContext field(lg::ElementContext ctx, lg::Rect r) const {
        ctx.pointerDown = ctx.pointerDown && origin_ && r.contains(*origin_);
        return ctx;
    }

    GlassButtonState button(const lg::ElementContext& ctx, lg::Rect r, bool owner, bool enabled = true) {
        auto state = buttonState(ctx, r, false, enabled);
        const bool active = enabled && ctx.windowActive;
        const bool releasing = !origin_ && (releasing_ || motion_.moving()) && sameRect(bounds_, r);
        if (releasing && active) {
            const float dt = lastTime_ >= 0.f ? lg::clampf(ctx.time - lastTime_, 0.f, 0.05f) : 0.f;
            lastTime_ = ctx.time;
            motion_.step(dt, true, ctx.reducedMotion);
            if (!motion_.moving()) releasing_ = false;
            state.offset = motion_.effectiveOffset(true, !ctx.reducedMotion);
            return state;
        }
        if (!owner || !origin_ || !active) return state;
        if (!anchor_.tracking) {
            if (!r.contains(*origin_)) return state;
            anchor_.update(r, *origin_);
            motion_.onPointerDown(*origin_);
            lastTime_ = ctx.time;
        }
        bounds_ = r;
        anchor_.update(r, pointer_);
        motion_.onPointerMove(pointer_, r.contains(pointer_), r);
        const float dt = lastTime_ >= 0.f ? lg::clampf(ctx.time - lastTime_, 0.f, 0.05f) : 0.f;
        lastTime_ = ctx.time;
        motion_.step(dt, true, ctx.reducedMotion);
        state.pressed = state.hovered;
        state.shine = anchor_;
        state.offset = motion_.effectiveOffset(true, !ctx.reducedMotion);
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
    const lg::Rect visualR{r.x + (active ? state.offset.x : 0.f),
                           r.y + (active ? state.offset.y : 0.f), r.w, r.h};
    auto face = lg::makeGlassCmd(ctx, visualR, visualR.h * .5f, variant, tint, clip,
                                 active && state.hovered, active && (state.pressed || state.shine.tracking));
    lg::applyGlassButtonMaterial(ctx, face, nullptr, tinted);
    if (!tinted) face.fillColor = glassButtonWhiteTint(ctx.darkMode);
    if (active && face.shapeCount > 0) state.shine.apply(face, visualR);
    face.transparency = 1.f - opacity * (state.enabled ? 1.f : .5f);
    (overlay ? out.glassOverlay : out.glassMain).push_back(face);
    if (active && state.focused && ctx.showButtonFocusRings) {
        auto& rects = overlay ? out.uiOverlayRects : out.uiMainRects;
        rects.push_back(lg::makeRectCmd(ctx, visualR.inset(-2.f), visualR.h * .5f + 2.f, {},
                                       lg::themeFor(ctx).accentBlue, 2.f, {}, 0, 0, clip));
    }
}

// Resolve the crystal-glass wash color for a lifted/reordering tab.
// Matches macOS 27.3 Safari: low-opacity translucent fill (~0.36 light, ~0.28 dark)
// so underlying tab icons and text refract visibly through the lifted lens.
inline lg::Vec4 draggedTabWashColor(const lg::ElementContext& ctx, lg::Vec4 restingColor, float amount = 1.f) {
    lg::Vec4 base = restingColor;
    if (ctx.darkMode) {
        if (base.w <= 0.f) {
            base = lg::Vec4::hex(0x2c2c2e, 1.f);
        } else {
            const float luma = 0.2126f * base.x + 0.7152f * base.y + 0.0722f * base.z;
            if (luma > 0.45f) {
                if (base.w < 0.45f) {
                    const auto charcoal = lg::Vec4::hex(0x17191a);
                    const float a = lg::clampf(base.w, 0.f, 1.f);
                    base.x = lg::lerpf(charcoal.x, base.x, a);
                    base.y = lg::lerpf(charcoal.y, base.y, a);
                    base.z = lg::lerpf(charcoal.z, base.z, a);
                } else {
                    base = lg::Vec4::hex(0x2c2c2e, 1.f);
                }
            }
        }
        base.w = 0.28f * lg::clampf(amount, 0.f, 1.f);
        return base;
    }
    if (base.w <= 0.f) {
        base = lg::Vec4::hex(0xffffff, 1.f);
    } else {
        // Keep light neutral tabs crisp luminous white while preserving subtle
        // color hints on chromatic or private-tinted tabs.
        const float chroma = std::max({base.x, base.y, base.z}) - std::min({base.x, base.y, base.z});
        if (chroma < 0.08f) base = lg::Vec4::hex(0xffffff, 1.f);
    }
    base.w = 0.36f * lg::clampf(amount, 0.f, 1.f);
    return base;
}

// Smoothly blend the landing tab pill back into its resting glass material.
inline void tintDraggedTab(const lg::ElementContext& ctx, lg::GlassCmdGPU& glass, float amount,
                           lg::Vec4 restingColor) {
    if (amount <= 0.f) return;
    auto wash = draggedTabWashColor(ctx, restingColor, amount);
    wash.w = glass.tintColor.w + (1.f - glass.tintColor.w) * wash.w;
    glass.tintColor = wash;
}

// Match live macOS 27.3 Safari dragged-tab Liquid Glass:
// Crystal LensKnob optical path with 360-degree meniscus edge refraction,
// Cauchy RGB spectral dispersion, subtle ~1.5pt softness, luminous translucent
// wash (~0.36 light / ~0.28 dark), crisp specular rim, and soft elevation shadow.
inline void drawReorderingTabGlass(const lg::ElementContext& ctx, lg::DrawList& out, lg::Rect card,
                                   float tintAmount = 0.f, lg::Vec4 restingColor = {}) {
    if (card.w <= 0 || card.h <= 0) return;
    const float lift = lg::clampf(tintAmount, 0.f, 1.f);
    const float radius = card.h * 0.5f;
    auto glass = lg::makeGlassCmd(ctx, card, radius, lg::GlassVariant::LensKnob);
    // Use uniform 360-degree perimeter meniscus refraction (top, bottom, left, right caps)
    // so icons and text behind the dragged pill wrap into both horizontal rims and side caps.
    glass.lensContentScale = 0.f;
    glass.lensAxisScale = 0.f;
    const float ramp = lg::lerpf(0.65f, 1.f, lift);
    glass.refractionAmount = 14.5f * ramp * ctx.optRefract;
    glass.refractionHeight = 7.0f * ctx.optBevel;
    glass.blurMix = 0.f;
    glass.lensSoftness = 1.55f * ctx.optBlur;
    glass.dispersion = 0.9f * ramp;
    glass.saturation = ctx.darkMode ? 1.12f : 1.06f;
    glass.rimHighlightAmount = (ctx.darkMode ? 0.48f : 0.44f) * ctx.optRim;
    glass.shadowOffsetY = 2.5f * ramp;
    glass.shadowBlur = 6.5f * ramp;
    glass.shadowAlpha = (ctx.darkMode ? 0.30f : 0.028f) * ramp * ctx.optShadow;
    glass.fillColor = draggedTabWashColor(ctx, restingColor, lg::lerpf(0.80f, 1.f, lift));
    glass.tintColor = {};
    glass.hoverAmount = 0.f;
    glass.pressAmount = 0.f;
    glass.hdrHoverShine = 0.f;
    glass.hdrPressShine = 0.f;
    out.glassOverlay.push_back(glass);
}

inline void drawGlassCapsuleButton(const lg::ElementContext& ctx, lg::DrawList& out, lg::Rect r,
                                   const std::string& title, GlassButtonState state, bool emphasized = false,
                                   bool overlay = true, lg::Vec4 clip = {}) {
    const bool primary = emphasized && state.enabled;
    drawGlassButtonFace(ctx, out, r, state, overlay, clip, primary ? lg::Vec4::hex(0x007aff) : lg::Vec4{});
    auto ink = primary ? lg::Vec4::hex(0xffffff) : lg::themeFor(ctx).textPrimary;
    if (!state.enabled || !ctx.windowActive) ink.w *= .42f;
    else if (state.pressed) ink.w *= .78f;
    const bool active = state.enabled && ctx.windowActive;
    lg::putTextCmd(ctx, out, title, r.center().x + (active ? state.offset.x : 0.f),
                   r.center().y + (active ? state.offset.y : 0.f), 13.f, lg::FontWeight::Regular,
                   ink, 1, overlay ? 2 : 1, clip);
}

} // namespace safarium
