#pragma once
#include "elements.hpp"
#include <algorithm>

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

} // namespace safarium
