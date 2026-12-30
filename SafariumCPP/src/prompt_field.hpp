#pragma once
#include "elements.hpp"
#include <algorithm>
#include <cmath>

namespace safarium {

// Keep the visible row count and the editor's caret/selection layout in sync.
class PromptField : public lg::TextArea {
    bool needsMeasure_ = true;
    float measuredScale_ = 0.f;

public:
    PromptField() {
        overlay = true;
        config.wrap = true;
        config.useGlassSurface = false;
        config.cornerRadius = 17.5f;
        config.fontSize = 13.5f;
        config.lineHeight = 16.f;
        config.padX = 11.f;
        config.padY = 10.f;
    }

    void setValue(const std::string& text) {
        TextArea::setValue(text);
        needsMeasure_ = true;
    }

    bool input(const lg::InputEvent& e, float seconds) {
        const bool handled = TextArea::input(e, seconds);
        if (handled && e.type == lg::InputEvent::KeyDown) needsMeasure_ = true;
        return handled;
    }

    float fitHeight(const lg::ElementContext& ctx, lg::Renderer& renderer, float width, size_t maxRows = 3) {
        const float scale = ctx.custom ? lg::clampf(ctx.custom->theme.fontScale, .5f, 2.5f) : 1.f;
        if (needsMeasure_ || frame.w != width || measuredScale_ != scale) {
            // TextArea exposes measured rows after drawing. Reuse its cached layout
            // for the visible pass so hard breaks and soft wraps agree exactly.
            frame.w = width;
            if (frame.h <= 0.f) frame.h = 36.f;
            lg::DrawList measurement;
            TextArea::draw(ctx, measurement, renderer);
            needsMeasure_ = false;
            measuredScale_ = scale;
        }
        const size_t rows = std::clamp<size_t>(lineCount(), 1, maxRows);
        config.padY = rows == 1 ? 10.f : 8.f;
        return 2.f * config.padY + float(rows) * config.lineHeight * scale;
    }
};

// Shared prompt textbox styling & enter/exit focus transition (matching Notify Me's
// "Describe a change…" field: #e7e7e7 -> #fafafa fill, 0.13 black -> blue focus border,
// 2.75pt soft blue focus halo animating smoothly over 0.15s).
namespace prompt_style {

constexpr float kFocusDuration = 0.15f;
constexpr float kOuterInset = 2.5f;
constexpr float kOuterRadius = 20.f;
constexpr float kHaloStroke = 2.75f;
constexpr float kInnerStroke = 0.95f;

inline lg::Vec4 unfocusedFill() { return lg::Vec4::hex(0xe7e7e7); }
inline lg::Vec4 focusedFill() { return lg::Vec4::hex(0xfafafa); }
inline lg::Vec4 unfocusedBorder() { return lg::Vec4::rgba(0.f, 0.f, 0.f, 0.13f); }
inline lg::Vec4 focusedBorder() { return lg::Vec4::rgba(0.44f, 0.61f, 0.87f, 0.33f); }
inline lg::Vec4 focusHaloColor() { return lg::Vec4::rgba(0.51f, 0.70f, 1.f, 0.46f); }
inline lg::Vec4 caretColor() { return lg::Vec4::rgba(0.00f, 0.48f, 1.00f, 1.00f); }
inline lg::Vec4 textColor() { return lg::Vec4::hex(0x262626); }
inline lg::Vec4 placeholderColor() { return lg::Vec4::rgba(0.45f, 0.45f, 0.45f, 1.f); }

inline bool stepFocusTransition(float& value, bool focused, float dt, bool reducedMotion) {
    const float target = focused ? 1.f : 0.f;
    if (reducedMotion || dt <= 0.f) {
        const bool changed = value != target;
        value = target;
        return changed;
    }
    const float step = dt / kFocusDuration;
    const float prev = value;
    if (value < target) value = std::min(target, value + step);
    else if (value > target) value = std::max(target, value - step);
    return std::fabs(value - prev) > 1e-6f;
}

inline void configureSurface(PromptField& field, lg::Vec4 textCol = textColor()) {
    field.config.fillColor = lg::Vec4::rgba(0.f, 0.f, 0.f, 0.f);
    field.config.borderColor = lg::Vec4{};
    field.config.borderWidth = 0.f;
    field.config.focusBorderColor = lg::Vec4{};
    field.config.focusBorderWidth = 0.f;
    field.config.focusHaloWidth = 0.f;
    field.config.showFocusRing = false;
    field.config.caretColor = caretColor();
    field.config.textColor = textCol;
    field.config.placeholderColor = placeholderColor();
}

inline void drawPillSurface(const lg::ElementContext& ctx, lg::DrawList& dl, lg::Rect outer,
                            float focusAnim, float innerRadius, lg::Vec4 clip,
                            lg::Vec4 idleFill = unfocusedFill(),
                            lg::Vec4 idleBorder = unfocusedBorder(),
                            float idleStroke = kInnerStroke) {
    const float t = lg::clampf(focusAnim, 0.f, 1.f);
    if (t > 0.005f) {
        lg::Vec4 halo = focusHaloColor();
        halo.w *= t;
        dl.uiOverlayRects.push_back(lg::makeRectCmd(ctx, outer, kOuterRadius, {}, halo, kHaloStroke, {}, 0.f, 0.f, clip));
    }
    const lg::Rect inner = outer.inset(kOuterInset);
    const lg::Vec4 fill = lg::lerp4(idleFill, focusedFill(), t);
    const lg::Vec4 border = lg::lerp4(idleBorder, focusedBorder(), t);
    const float stroke = lg::lerpf(idleStroke, kInnerStroke, t);
    dl.uiOverlayRects.push_back(lg::makeRectCmd(ctx, inner, innerRadius, fill, border, stroke, {}, 0.f, 0.f, clip));
}

} // namespace prompt_style

} // namespace safarium
