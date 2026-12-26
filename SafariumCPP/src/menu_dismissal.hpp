#pragma once

#include "elements.hpp"
#include <algorithm>

namespace safarium {

// Keep only the last painted menu layers. Input, callbacks and menu ownership
// end immediately on dismissal, even when the owning sheet also disappears.
class MenuDismissal {
    using List = lg::DrawList;
    using Start = List::OverlayStart;
    struct Layer {
        std::vector<lg::GlassCmdGPU> glass;
        std::vector<lg::UIRectCmdGPU> rects;
        std::vector<List::TextCall> texts;
        std::vector<lg::ImageCall> images;

        void capture(const List& out, Start begin, Start end) {
            glass.assign(out.glassOverlay.begin() + begin.glass, out.glassOverlay.begin() + end.glass);
            rects.assign(out.uiOverlayRects.begin() + begin.rects, out.uiOverlayRects.begin() + end.rects);
            texts.assign(out.texts.begin() + begin.texts, out.texts.begin() + end.texts);
            images.assign(out.images.begin() + begin.images, out.images.begin() + end.images);
            for (auto& image : images) image.afterRects -= std::min(image.afterRects, begin.rects);
        }

        void paint(List& out, float opacity) const {
            const List::ScopedOverlayGroup group(out, List::OverlayLayer::Menu);
            const lg::ScopedPopoverTransform fade(out, {{}, 1.f, opacity});
            const size_t base = out.uiOverlayRects.size();
            out.glassOverlay.insert(out.glassOverlay.end(), glass.begin(), glass.end());
            out.uiOverlayRects.insert(out.uiOverlayRects.end(), rects.begin(), rects.end());
            out.texts.insert(out.texts.end(), texts.begin(), texts.end());
            for (auto image : images) {
                image.afterRects += base;
                out.images.push_back(std::move(image));
            }
        }
    };

    std::vector<Layer> layers_;
    lg::Rect popupFrame_{};
    bool hostedOnPopover_ = false;

    static bool hasPopover(const List& popup) {
        return std::any_of(popup.glassOverlay.begin(), popup.glassOverlay.end(),
                           [](const auto& g) { return g.menuSurface && g.shapeCount == 2; });
    }
    lg::Vec2 viewport_{};
    float started_ = -1.f;

    bool capture(const List& out, size_t firstBorder) {
        size_t count = 0;
        for (size_t i = 0; i < out.overlayStarts.size(); ++i) {
            const auto begin = out.overlayStarts[i];
            if (begin.priority < static_cast<uint8_t>(List::OverlayLayer::Menu)) continue;
            const auto end = i + 1 < out.overlayStarts.size() ? out.overlayStarts[i + 1] :
                Start{out.glassOverlay.size(), out.uiOverlayRects.size(), out.texts.size(), out.images.size()};
            if (begin.glass == end.glass || begin.glass >= out.glassOverlay.size()) continue;
            const auto& panel = out.glassOverlay[begin.glass];
            // Arrowed popovers already have their own closing spring.
            if (!panel.menuSurface || panel.shapeCount != 1) continue;
            if (count == layers_.size()) layers_.emplace_back();
            layers_[count++].capture(out, begin, end);
        }
        if (!count) return false;
        layers_.resize(count);
        // finishMenuOverlays adds the dark contact lines after the menu groups.
        auto& rects = layers_.back().rects;
        rects.insert(rects.end(), out.uiOverlayRects.begin() + firstBorder, out.uiOverlayRects.end());
        return true;
    }

public:
    bool animating() const { return started_ >= 0.f; }
    void clear() {
        layers_.clear();
        started_ = -1.f;
    }

    void finish(const lg::ElementContext& ctx, List& out, size_t firstBorder) {
        if (ctx.reducedMotion) return clear();
        auto* popup = out.popupTarget;
        const bool overflow = popup && popup->popupFrame.w > 0 && capture(*popup, popup->uiOverlayRects.size());
        if (overflow || capture(out, firstBorder)) {
            hostedOnPopover_ = overflow && hasPopover(*popup);
            popupFrame_ = overflow ? popup->popupFrame : lg::Rect{};
            viewport_ = {ctx.vpW, ctx.vpH};
            started_ = -1.f;
            return;
        }
        if (layers_.empty()) return;
        if (viewport_.x != ctx.vpW || viewport_.y != ctx.vpH) return clear();
        const bool livePopup = popup && popup->popupFrame.w > 0;
        if (popupFrame_.w > 0 && (!popup || (livePopup && (!hostedOnPopover_ || !hasPopover(*popup)))))
            return clear();

        constexpr float duration = .15f;
        if (!animating()) started_ = ctx.time;
        const float remaining = 1.f - (ctx.time - started_) / duration;
        if (remaining <= 0.f) return clear();
        if (popupFrame_.w > 0) {
            if (livePopup) {
                // A detached Downloads panel keeps its own input. Reserve
                // enough room for the fading menu even if a row was removed.
                auto& area = popup->popupFrame;
                const float x = std::min(area.x, popupFrame_.x), y = std::min(area.y, popupFrame_.y);
                area = {x, y, std::max(area.right(), popupFrame_.right()) - x,
                              std::max(area.bottom(), popupFrame_.bottom()) - y};
            } else {
                popup->popupFrame = popupFrame_;
                popup->popupIgnoresMouse = true;
            }
        }
        auto& target = popupFrame_.w > 0 ? *popup : out;
        const float opacity = remaining * remaining * (3.f - 2.f * remaining);
        for (const auto& layer : layers_) layer.paint(target, opacity);
    }
};

} // namespace safarium
