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
