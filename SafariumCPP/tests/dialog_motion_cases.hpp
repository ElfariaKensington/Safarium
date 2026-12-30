#pragma once
#include "site_permission.hpp"
#include "website_data.hpp"
#include "welcome.hpp"
#include <stdexcept>

inline void runDialogMotionTests() {
    using namespace lg;
    using namespace safarium;
    using E = InputEvent;
    Renderer renderer;
    auto check = [](bool value, const char* reason) {
        if (!value) throw std::runtime_error(reason);
    };
    auto exercise = [&](auto input, auto draw, auto moving, Vec2 start) {
        ElementContext ctx{};
        ctx.vpW = 960;
        ctx.vpH = 720;
        ctx.windowActive = true;
        DrawList out;
        auto frame = [&] {
            ctx.time += 1.f / 60;
            out.clear();
            draw(ctx, out);
            check(!out.glassOverlay.empty(), "Missing glass panel");
            return out.glassOverlay.front().shapes[0];
        };
        auto send = [&](E::Type type, Vec2 p) {
            ctx.mouse = p;
            ctx.pointerDown = type == E::MouseDown || (type == E::MouseMove && ctx.pointerDown);
            input(InputEvent{type, p.x, p.y}, ctx);
        };
        for (int i = 0; i < 24; ++i) frame();
        auto rest = frame();
        const Vec2 end = start + Vec2{360,0};
        send(E::MouseDown, start);
        send(E::MouseMove, end);
        ElasticPanelDrag reference;
        reference.onPointerDown(start);
        reference.onPointerMove(end);
        for (int i = 0; i < 18; ++i) {
            reference.step(1.f/60, true);
            auto face = frame();
            check(std::abs(face.cx - rest.cx - reference.offset().x) < .01f &&
                  face.stretchX == rest.stretchX && face.stretchY == rest.stretchY && face.scale == rest.scale,
                  "Horizontal panel movement must preserve its size");
        }
        send(E::MouseUp, end);
        check(moving(), "Release must keep drawing the return spring");
        bool overshoot = false;
        for (int i = 0; i < 64; ++i) overshoot |= frame().cx < rest.cx - .02f;
        check(overshoot && frame().cx == rest.cx, "Panel must bounce and settle");
        for (auto cancel : {E::FocusLost, E::Cancel}) {
            send(E::MouseDown, start);
            send(E::MouseMove, start + Vec2{0,280});
            const auto vertical = frame();
            check(vertical.cy > rest.cy && vertical.stretchY == rest.stretchY && vertical.stretchX == rest.stretchX,
                  "Vertical panel movement must preserve its size");
            send(cancel, end);
            send(E::MouseMove, end);
            for (int i = 0; i < 64; ++i) frame();
            auto settled = frame();
            check(settled.cx == rest.cx && settled.cy == rest.cy, "Cancelled panel kept tracking");
        }
        ctx.reducedMotion = true;
        send(E::MouseDown, start);
        send(E::MouseMove, end);
        auto reduced = frame();
        check(reduced.cx == rest.cx && reduced.stretchX == rest.stretchX, "Reduced motion moved a panel");
        send(E::MouseUp, end);
    };
    SitePermissionDialog alert;
    bool replied = false;
    alert.present({}, "Allow access?", "", [&](bool) { replied = true; });
    {
        // Verify smooth entrance, stationary button drag release, and smooth exit.
        ElementContext ctx{};
        ctx.vpW = 960;
        ctx.vpH = 720;
        ctx.windowActive = true;
        DrawList out;
        auto drawAt = [&](float t) {
            ctx.time = t;
            out.clear();
            alert.draw(ctx, out, renderer);
        };
        drawAt(1.0f);
        check(alert.isOpen() && alert.isRendered() && alert.isAnimating(), "Alert entrance must animate");
        const float startY = out.glassOverlay.front().shapes[0].cy;
        drawAt(1.10f);
        const float midY = out.glassOverlay.front().shapes[0].cy;
        check(midY > startY, "Alert entrance must slide smoothly into place");
        drawAt(1.30f);
        check(!alert.isAnimating(), "Alert entrance must settle");
        Vec2 allowPt{};
        for (const auto& t : out.texts) if (t.text == "Allow") allowPt = {t.x, t.y};
        check(allowPt.x > 0 && allowPt.y > 0, "Missing Allow button");
        const float restBtnX = out.glassOverlay.back().shapes[0].cx;
        alert.input(InputEvent{E::MouseDown, allowPt.x, allowPt.y});
        alert.input(InputEvent{E::MouseMove, allowPt.x + 120.f, allowPt.y});
        for (int i = 1; i <= 30; ++i) drawAt(1.30f + i / 60.f);
        const float draggedBtnX = out.glassOverlay.back().shapes[0].cx;
        check(draggedBtnX > restBtnX + 4.f, "Dragged alert button must pull toward pointer");
        // Release after holding stationary: offset must rebound smoothly, not snap on frame 1.
        alert.input(InputEvent{E::MouseUp, allowPt.x + 120.f, allowPt.y});
        check(alert.isAnimating(), "Released alert button must keep display awake");
        drawAt(1.80f + 1.f / 60.f);
        const float releaseFrame1X = out.glassOverlay.back().shapes[0].cx;
        check(releaseFrame1X > restBtnX + 2.f, "Stationary button drag release must not snap abruptly");
        for (int i = 2; i <= 45; ++i) drawAt(1.80f + i / 60.f);
        check(std::abs(out.glassOverlay.back().shapes[0].cx - restBtnX) < 0.05f, "Released button must settle");
        // Smooth exit animation on dismiss.
        alert.dismiss();
        check(!alert.isOpen() && alert.isRendered() && alert.isAnimating(), "Alert exit must animate out");
        drawAt(2.65f);
        check(alert.isRendered() && !out.glassOverlay.empty(), "Alert must remain visible mid-exit");
        drawAt(2.90f);
        check(!alert.isRendered() && !alert.isAnimating(), "Alert must clear after exit completes");
    }
    alert.present({}, "Allow access?", "", [&](bool) { replied = true; });
    exercise([&](auto e, auto) { alert.input(e); },
             [&](auto c, auto& out) { alert.draw(c, out, renderer); },
             [&] { return alert.isAnimating(); }, {480,320});
    check(!replied, "Dragging an alert answered it");
    WebsiteDataSheet data;
    data.fetchRecords = [](auto done) { done({}); };
    data.open();
    exercise([&](auto e, auto) { data.input(e); },
             [&](auto c, auto& out) { data.draw(c, out, renderer, themeFor(c)); },
             [&] { return data.animating(); }, {480,165});
    WelcomeScreen welcome(false, {}, {}, loadImage);
    exercise([&](auto e, auto c) { welcome.input(e, c); },
             [&](auto c, auto& out) { welcome.draw(c, out, nullptr); },
             [&] { return welcome.animating(); }, {480,145});
}
