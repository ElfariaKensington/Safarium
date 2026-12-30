#pragma once
#include "glass_button_style.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace safarium {

// Shared macOS 27 rounded-rect ("square") Liquid Glass segmented tab control:
// rounded-rect track (r=7), white-tinted rectangular Liquid Glass resting thumb
// (r=5.5), and expanded refractive Liquid Glass loupe lens on press/drag.
struct SquareSegmentedControl {
    lg::Spring1D thumbSpring{0.f, 0.26f, 0.84f};
    lg::Spring1D liftSpring{0.f, 0.22f, 0.82f};
    bool dragging = false;
    float dragPos = 0.f;

    void snap(int index) {
        dragging = false;
        dragPos = float(std::clamp(index, 0, 1));
        thumbSpring.snap(dragPos);
        liftSpring.snap(0.f);
    }

    void cancelInteraction(int currentIndex) {
        dragging = false;
        thumbSpring.target = float(std::clamp(currentIndex, 0, 1));
        liftSpring.target = 0.f;
    }

    bool moving() const {
        return thumbSpring.moving() || liftSpring.moving();
    }

    void tick(float dt, bool reducedMotion, int currentIndex) {
        thumbSpring.target = dragging ? dragPos : float(std::clamp(currentIndex, 0, 1));
        liftSpring.target = dragging ? 1.f : 0.f;
        if (reducedMotion) {
            thumbSpring.snap(thumbSpring.target);
            liftSpring.snap(liftSpring.target);
        } else if (dt > 0.f) {
            thumbSpring.step(dt);
            liftSpring.step(dt);
        }
    }

    // Returns true if the event was consumed. Sets *outNextIndex when a drag/click commits.
    bool handleInput(const lg::InputEvent& ev, lg::Rect track, lg::Rect seg0, lg::Rect seg1,
                     int currentIndex, int* outNextIndex = nullptr) {
        using E = lg::InputEvent;
        const lg::Vec2 pt{ev.x, ev.y};
        const float span = std::max(1.f, seg1.center().x - seg0.center().x);
        const float norm = lg::clampf((pt.x - seg0.center().x) / span, 0.f, 1.f);

        if (dragging) {
            if (ev.type == E::MouseMove) {
                dragPos = norm;
                thumbSpring.target = norm;
                return true;
            }
            if (ev.type == E::MouseUp) {
                dragging = false;
                const int next = norm >= 0.5f ? 1 : 0;
                if (outNextIndex) *outNextIndex = next;
                thumbSpring.target = float(next);
                liftSpring.target = 0.f;
                return true;
            }
            if (ev.type == E::Cancel || ev.type == E::FocusLost) {
                cancelInteraction(currentIndex);
                return true;
            }
            return true;
        }

        if (ev.type == E::MouseDown && track.w > 0.f && track.contains(pt)) {
            dragging = true;
            dragPos = norm;
            thumbSpring.target = norm;
            liftSpring.target = 1.f;
            return true;
        }
        return false;
    }

    void draw(const lg::ElementContext& c, lg::DrawList& out, lg::Rect track,
              lg::Rect seg0, lg::Rect seg1,
              const std::string& label0, const std::string& label1,
              lg::Vec4 labelColor0, lg::Vec4 labelColor1,
              float fontSize = 13.f,
              lg::FontWeight weight0 = lg::FontWeight::Regular,
              lg::FontWeight weight1 = lg::FontWeight::Regular,
              float opacity = 1.f,
              lg::Vec4 clip = {}) const {
        using namespace lg;
        const float alpha = clampf(opacity, 0.f, 1.f);
        if (alpha <= 0.002f) return;

        Vec4 trackFill = c.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, .12f) : Vec4::hex(0xe8e8ea);
        Vec4 trackBorder = c.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, .08f) : Vec4::rgba(0.f, 0.f, 0.f, .06f);
        trackFill.w *= alpha;
        trackBorder.w *= alpha;
        out.uiOverlayRects.push_back(makeRectCmd(c, track, 7.f, trackFill, trackBorder, 0.5f, {}, 0.f, 0.f, clip));

        const float segT = clampf(thumbSpring.value, 0.f, 1.f);
        const float lift = clampf(liftSpring.value, 0.f, 1.f);
        const Rect baseThumb{lerpf(seg0.x, seg1.x, segT), seg0.y,
                             lerpf(seg0.w, seg1.w, segT), seg0.h};
        const float restAlpha = (1.f - lift) * alpha;
        {
            DrawList::ScopedOverlayGroup segGroup(out, DrawList::OverlayLayer::Panel);
            if (restAlpha > 0.02f) {
                auto thumbGlass = makeGlassCmd(c, baseThumb, 5.5f, GlassVariant::ControlPill, {}, clip,
                                               c.windowActive && track.contains(c.mouse), false);
                applyGlassButtonMaterial(c, thumbGlass, nullptr, false);
                thumbGlass.fillColor = c.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, .24f)
                                                  : Vec4::rgba(1.f, 1.f, 1.f, .86f);
                thumbGlass.faceWhite = 1.f;
                thumbGlass.faceBlack = c.darkMode ? .06f : .02f;
                thumbGlass.rimHighlightAmount = (c.darkMode ? .26f : .50f) * c.optRim;
                thumbGlass.transparency = 1.f - restAlpha;
                thumbGlass.shadowAlpha *= alpha;
                out.glassOverlay.push_back(thumbGlass);
            }
            Vec4 col0 = labelColor0; col0.w *= alpha;
            Vec4 col1 = labelColor1; col1.w *= alpha;
            putTextCmd(c, out, label0, seg0.center().x, seg0.center().y, fontSize, weight0, col0, 1, 2, clip);
            putTextCmd(c, out, label1, seg1.center().x, seg1.center().y, fontSize, weight1, col1, 1, 2, clip);
        }

        if (lift * alpha > 0.02f) {
            const float padX = 7.f * lift;
            const float padY = 5.f * lift;
            const Rect lensRect{baseThumb.x - padX, baseThumb.y - padY,
                                baseThumb.w + padX * 2.f, baseThumb.h + padY * 2.f};
            const float lensRadius = lerpf(5.5f, 8.f, lift);
            auto lens = makeGlassCmd(c, lensRect, lensRadius, GlassVariant::LensKnob,
                                     {}, clip, true, true, false, 1.f, 1.f, 1.f);
            lens.refractionAmount *= lift * alpha;
            lens.dispersion *= lift * alpha;
            lens.rimHighlightAmount *= lift * alpha;
            lens.shadowAlpha *= lift * alpha;
            lens.transparency = 1.f - (1.f - lens.transparency) * alpha;
            // glassTopLens runs before panels. Sample the labels in the next panel pass.
            DrawList::ScopedOverlayGroup lensGroup(out, DrawList::OverlayLayer::Panel);
            out.glassOverlay.push_back(lens);
        }
    }
};

} // namespace safarium
