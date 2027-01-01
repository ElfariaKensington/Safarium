#pragma once

#include "browser_toolbar.hpp"
#include "separate_strip.hpp"
#include "vertical_rail.hpp"
#include <functional>

// Exercise the actual input and draw paths before the returning tabs settle.
inline void checkTabReorderMotion(const std::function<void(bool, const char*)>& check) {
    using namespace lg;
    using namespace safarium;
    using E = InputEvent;
    Renderer renderer;
    for (std::string mode : {"compact", "separate", "vertical"}) {
        const bool vertical = mode == "vertical", separate = mode == "separate";
        BrowserToolbar bar;
        bar.tabLayout = mode;
        bar.tabs = {{"A", "https://a.example"}, {"B", "https://b.example"}, {"C", "https://c.example"},
                    {"D", "https://d.example"}, {"E", "https://e.example"}};
        for (int i = 0; i < int(bar.tabs.size()); ++i) {
            bar.tabs[i].favicon = [i](const ElementContext& ctx, DrawList& dl, Rect r, float) {
                putTextCmd(ctx, dl, "icon" + std::to_string(i), r.center().x, r.center().y, 10,
                           FontWeight::Regular, Vec4::hex(0xffffff), 1, 1);
            };
        }
        bar.selected = 1;
        bar.showTabPreviews = false;
        bar.input(E::signal(E::FocusGained));
        int closed = -1;
        bar.onAction = [&](BrowserToolbar::Action action, int index) {
            if (action == BrowserToolbar::Action::Close) closed = index;
        };
        SeparateStrip strip;
        VerticalRail rail;
        auto layout = [&] {
            bar.layout(1024, 460);
            if (vertical) rail.layout({0, 0, VerticalRail::width, 460}, bar);
            if (separate) strip.layout({0, 52, 1024, SeparateStrip::kHeight}, bar);
        };
        auto frame = [&](float dt) {
            bar.tick(dt);
            if (vertical) rail.tick(dt);
            if (separate) strip.tick(dt);
            layout();
        };
        auto send = [&](E::Type type, Vec2 at) {
            auto ev = E::signal(type);
            ev.x = at.x;
            ev.y = at.y;
            if (type == E::KeyDown) ev.keyCode = KeyCode::Escape;
            if (vertical) rail.input(ev, bar);
            else if (separate) strip.input(ev, bar);
            else bar.input(ev);
            layout();
        };
        auto center = [&](int i) {
            if (vertical) return Vec2{rail.tabRect(i).center().x, rail.currentVisualY()[i] + VerticalRail::rowSize / 2};
            return (separate ? strip.tabRect(i) : bar.captureVisualTabRects()[i]).center();
        };
        auto hit = [&](Vec2 p) { return vertical ? rail.hit(p) : separate ? strip.tabAt(p) : bar.tabAt(p); };
        auto render = [&](bool dark = false) -> DrawList {
            DrawList dl;
            ElementContext c{};
            c.darkMode = dark;
            c.vpW = 1024;
            c.vpH = 460;
            c.windowActive = true;
            if (vertical) rail.draw(c, dl, renderer, bar);
            else if (separate) strip.draw(c, dl, renderer, bar);
            else bar.draw(c, dl, renderer);
            return dl;
        };
        auto icon = [&](int i) {
            for (const auto& cmd : render().texts) {
                if (cmd.text == "icon" + std::to_string(i)) return Vec2{cmd.x, cmd.y};
            }
            check(false, "Expected a visible tab icon");
            return Vec2{};
        };
        auto neighborVisibleUnderTab = [&](const DrawList& dl) {
            return std::any_of(dl.texts.begin(), dl.texts.end(), [&](const auto& cmd) {
                if (cmd.text != "icon3" || hit({cmd.x,cmd.y}) != 1) return false;
                const auto clip = cmd.clipRect;
                return clip.z <= 0 || clip.w <= 0 || Rect{clip.x,clip.y,clip.z,clip.w}.contains({cmd.x,cmd.y});
            });
        };
        layout();
        frame(.5f);
        const auto origin = center(1), drop = center(3);
        if (!vertical) {
            auto previewHeight = [&] {
                DrawList dl, popup;
                dl.popupTarget = &popup;
                ElementContext c{};
                c.windowActive = true;
                if (separate) strip.draw(c, dl, renderer, bar);
                else bar.draw(c, dl, renderer);
                return popup.popupFrame.h;
            };
            const Vec2 outside = origin + Vec2{0, 100};
            const float neighbor = center(2).x;
            send(E::MouseDown, origin);
            send(E::MouseMove, outside);
            const float first = previewHeight();
            frame(.08f);
            const float middle = previewHeight(), moving = center(2).x;
            frame(.20f);
            const float full = previewHeight();
            check(first == (separate ? 50.f : 54.f) && first < middle && middle < full &&
                  full == TabDrag{}.previewHeight + 24.f, "Tear-off skipped the transition from pill to preview");
            check(neighbor > moving && moving > center(2).x, "Remaining tabs did not slide into the vacated slot");
            send(E::MouseMove, origin);
            frame(.09f);
            check(previewHeight() > first && previewHeight() < full, "Reentry skipped the reverse preview transition");
            frame(.2f);
            check(previewHeight() == 0 && !render().glassOverlay.empty(), "The lifted tab failed to rejoin the strip");
            send(E::MouseMove, outside);
            frame(.3f);
            const float beforeCancel = center(2).x;
            send(E::KeyDown, outside);
            frame(.04f);
            check(center(2).x > beforeCancel && center(2).x < neighbor, "Escape snapped the displaced tabs back");
            frame(.4f);
            check(std::abs(center(2).x - neighbor) < .1f && bar.tabs[1].title == "B",
                  "Escape did not restore the source slots and original tab order");
            bar.setReducedMotion(true);
            layout();
            send(E::MouseDown, origin);
            send(E::MouseMove, outside);
            check(previewHeight() == full, "Reduce Motion did not skip the preview transition");
            send(E::Cancel, outside);
            bar.setReducedMotion(false);
            layout();
            frame(.5f);

            for (bool dark : {true, false}) {
                const auto rest = render(dark);
                const auto tab = std::find_if(rest.glassMain.begin(), rest.glassMain.end(),
                                              [](const auto& g) { return g.tabContact > 0; });
                check(tab != rest.glassMain.end(), "Missing resting tab glass");
                if (tab == rest.glassMain.end()) continue;
                const auto before = tab->tintColor.w > 0 ? tab->tintColor : tab->fillColor;
                send(E::MouseDown, origin);
                send(E::MouseMove, origin + Vec2{12, 0});
                frame(.18f);
                const auto lifted = render(dark);
                check(!lifted.glassOverlay.empty(), "Missing lifted tab glass");
                if (!lifted.glassOverlay.empty()) {
                    const auto& glass = lifted.glassOverlay.back();
                    const auto wash = glass.fillColor;
                    check(glass.blurMix < .01f && glass.lensContentScale == 0.f && glass.refractionAmount >= 12.f &&
                          glass.dispersion > .5f && glass.lensSoftness > .5f,
                          "The lifted tab must use the crystal lens glass with perimeter refraction and dispersion");
                    check(wash.w > .20f && wash.w < .45f && glass.tintColor.w == 0.f,
                          "The lifted tab must keep a translucent crystal wash instead of opaque tint paint");
                    if (dark) {
                        const float luma = 0.2126f * wash.x + 0.7152f * wash.y + 0.0722f * wash.z;
                        check(luma < .30f, "Dark lifted tab wash must remain charcoal");
                    }
                }
                send(E::KeyDown, origin);
                frame(.4f);
            }
            // Dark webpage pills (#d1d1cb @ 0.16), empty fallbacks (#ffffff @ 0.095), and
            // stale light-tab fills (#ffffff @ 0.54) must stay dark charcoal crystal glass.
            {
                ElementContext darkCtx{};
                darkCtx.vpW = 900;
                darkCtx.vpH = 600;
                darkCtx.darkMode = true;
                darkCtx.windowActive = true;
                for (Vec4 src : {Vec4::hex(0xd1d1cb, .16f), Vec4::hex(0x868686, .16f),
                                 Vec4::hex(0xffffff, .54f), Vec4{}}) {
                    DrawList dl;
                    drawReorderingTabGlass(darkCtx, dl, {20, 10, 180, 30}, 1.f, src);
                    check(!dl.glassOverlay.empty(), "Missing dark dragged tab glass");
                    const auto wash = dl.glassOverlay.back().fillColor;
                    const float luma = 0.2126f * wash.x + 0.7152f * wash.y + 0.0722f * wash.z;
                    check(wash.w > .20f && wash.w < .35f && luma < .30f,
                          "Dark dragged tab must stay dark translucent charcoal glass");
                }
            }
        }
        send(E::MouseDown, origin);
        send(E::MouseMove, drop);
        if (!vertical) {
            const auto glassAlpha = [&](const DrawList& dl, bool held) {
                for (const auto& g : (held ? dl.glassOverlay : dl.glassMain))
                    if (g.shapeCount && (held || g.tabContact > 0))
                        return held ? g.refractionAmount : g.tintColor.w;
                return 0.f;
            };
            check(neighborVisibleUnderTab(render()), "Lifted glass needs the neighbor in its backdrop");
            const float start = center(2).x;
            frame(1.f / 120);
            const float firstFrame = center(2).x;
            const float refract0 = glassAlpha(render(), true);
            frame(.06f);
            check(refract0 > 0 && glassAlpha(render(), true) > refract0, "Glass refraction must grow with horizontal pickup");
            check(start > firstFrame && firstFrame > center(2).x && firstFrame - center(2).x > 3 * (start - firstFrame),
                  "Neighboring tabs should accelerate smoothly into the gap");
            send(E::KeyDown, drop);
            frame(.02f);
            const float returningTint = glassAlpha(render(), false);
            frame(.3f);
            check(returningTint > 0 && returningTint < .40f && glassAlpha(render(), false) == 0,
                  "Returning glass must fade the tint and restore the resting surface");
            send(E::MouseDown, origin);
            send(E::MouseMove, drop);
        }
        for (int i = 0; i < 36; ++i) frame(1.f / 60);
        send(E::KeyDown, drop);
        frame(1.f / 60);
        const auto returning = center(1), displaced = center(2);
        check(hit(displaced) == 2, "Escape must leave the displaced tab under its visible icon");
        check(hit(returning) == 1, "A returning tab must stay above the icons it passes");
        check(!neighborVisibleUnderTab(render()), "A neighbor bled through the returning tab");
        send(E::MiddleMouseDown, displaced);
        send(E::MiddleMouseUp, displaced);
        check(closed == 2, "Middle click closed a different tab during the return");
        send(E::MouseDown, returning);
        const Vec2 next = returning + (vertical ? Vec2{0, -8} : Vec2{-8, 0});
        send(E::MouseMove, next);
        const int picked = vertical ? rail.draggedTab() : separate ? strip.draggedTab() : bar.draggedTab();
        check(picked == 1, "Picking up the same tab during its return grabbed a neighbor");
        const DrawList lifted = render();
        check(!lifted.glassOverlay.empty() && lifted.glassOverlay.back().shapes[0].hy > (vertical ? 15.f : separate ? 13.f : 15.f),
              "A second pickup reset the tab's lift");
        send(E::Cancel, next);
        for (int i = 0; i < 36; ++i) frame(1.f / 60);
        check(bar.tabs[1].title == "B" && bar.selected == 1, "Cancelled pickup changed the tab order or selection");

        // Pick up C before B finishes its return through D.
        send(E::MouseDown, origin);
        send(E::MouseMove, drop);
        for (int i = 0; i < 36; ++i) frame(1.f / 60);
        send(E::KeyDown, drop);
        frame(1.f / 60);
        const auto grabC = center(2);
        const auto dragC = grabC + (vertical ? Vec2{0, -8} : Vec2{-8, 0});
        send(E::MouseDown, grabC);
        send(E::MouseMove, dragC);
        const DrawList interrupted = render();
        check(bar.selected == 2, "A different tab could not be picked up during a return");
        check(std::any_of(interrupted.texts.begin(), interrupted.texts.end(), [](const auto& cmd) {
            return cmd.text == "icon1" && cmd.drawScale > 1.02f;
        }), "Picking up a neighbor collapsed the previous tab's lift");
        check(hit(icon(1)) == 1, "A previous return lost hit priority during a second pickup");
        check(!neighborVisibleUnderTab(interrupted), "A neighbor bled through an interrupted return");
        send(E::Cancel, dragC);
        for (int i = 0; i < 36; ++i) frame(1.f / 60);
        bar.select(1);
        frame(.5f);
        if (!vertical && !separate) {
            bar.select(4);
            frame(1.f / 60);
            const auto visibleC = icon(2);
            check(hit(visibleC) == 2, "Compact switch hit the destination slot instead of the visible tab");
            closed = -1;
            send(E::MiddleMouseDown, visibleC);
            send(E::MiddleMouseUp, visibleC);
            check(closed == 2, "Middle click during a compact switch closed the next tab");
            // Closing ends a switch. Start the same transition again for pickup.
            bar.select(1);
            frame(.5f);
            bar.select(4);
            frame(1.f / 60);
            const auto grab = icon(2) + Vec2{19,0};
            send(E::MouseDown, grab);
            send(E::MouseMove, grab + Vec2{7,0});
            check(bar.draggedTab() == 2 && std::abs(center(2).x - grab.x) < 50,
                  "Compact pickup during a switch lost the tab under the cursor");
            send(E::Cancel, grab);
            bar.select(1);
            frame(.5f);
        }
        send(E::MouseDown, origin);
        send(E::MouseMove, drop);
        frame(1.f / 60);
        send(E::MouseUp, drop);
        const auto landed = center(bar.selected);
        check(bar.tabs[bar.selected].title == "B" && hit(landed) == bar.selected,
              "A quick drop lost the returning tab under the pointer");
        if (separate || vertical) {
            const DrawList landing = render();
            check(std::any_of(landing.glassMain.begin(), landing.glassMain.end(), [&](const auto& g) {
                return g.shapeCount && g.tabContact > 0 && std::abs(g.shapes[0].cx - landed.x) < 1 &&
                       std::abs(g.shapes[0].cy - landed.y) < 1;
            }), "The selection pill jumped to the previous slot on drop");
        }
        bar.setReducedMotion(true);
        layout();
        frame(1.f / 60);
        check((center(1) - origin).lenSq() < 1.f || (!vertical && !separate),
              "Reduced motion did not finish an interrupted tab return");
    }
}
