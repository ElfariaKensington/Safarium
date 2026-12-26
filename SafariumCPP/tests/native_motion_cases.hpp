#pragma once

#include "safarium_app.hpp"
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace safarium {

// Use the real child view. A shell translation changes the punchout, while
// Chromium elasticity moves pixels inside an unchanged punchout.
inline int exerciseNativePageMotion(SafariumApp& app, lg::Renderer& renderer,
                                    const std::filesystem::path& dir, auto draw) {
    using namespace lg;
    auto fail = [](const char* message) { std::cerr << "Native page motion: " << message << '\n'; return 1; };
    auto wait = [&](auto condition, int limit = 200) {
        for (int i = 0; i < limit; ++i) {
            draw();
            if (condition()) return true;
        }
        return false;
    };
    auto slot = [&]() -> const auto& { return app.activeWebSlotForTesting(); };
    auto input = [&](InputEvent::Type type, ScrollPhase phase, float delta, int x = 630, int contacts = -1) {
        auto e = InputEvent::signal(type);
        e.x = float(x); e.y = 420; e.phase = phase; e.precise = true;
        if (type == InputEvent::Scroll) e.dy = delta;
        if (type == InputEvent::Magnify) e.magnification = delta;
        if (contacts >= 0) {
            e.contactCount = contacts;
            e.contactSource = GestureContactSource::PhysicalIndirect;
        }
        app.onInput(e);
    };
    auto scroll = [&](ScrollPhase phase, float dy, int x = 630) { input(InputEvent::Scroll, phase, dy, x); };
    app.setReducedMotion(false);
    const auto file = dir / "diagram.html";
    std::ofstream(file) << R"HTML(<!doctype html><title>Diagram</title>
        <style>
        body {margin:0; height:1942px; background:linear-gradient(white 0 1892px,blue 1892px)}
        #diagram {position:absolute;left:400px;top:480px;width:500px;height:420px;background:#ccc}
        </style><div id="diagram"></div>
        <script>
        let up=0,down=0;
        document.querySelector('#diagram').addEventListener('wheel',event=>{
            event.preventDefault();
            event.stopPropagation();
            if (event.deltaY < 0) up-=event.deltaY;
            else down+=event.deltaY;
            if (down >= 999) document.title='Panned down';
            else if (up >= 999) document.title='Panned up';
        },{passive:false});
        scrollTo(0,358);
        </script>)HTML";
    app.navigateActiveTab("file://" + file.string());
    if (!wait([&]{return !app.isActiveWebLoading() && slot().viewport.y == 358 && slot().viewport.height > 0;}))
        return fail("Diagram did not reach its starting position");
    const auto rest = draw();
    if (!slot().tab->hasNativeChildView() || rest.w != 1200) return fail("Missing native surface");
    auto stationary = [&](lg::Rect r) {
        return r.x == rest.x && r.y == rest.y && r.w == rest.w && r.h == rest.h;
    };
    for (float sign : {1.f, -1.f}) {
        scroll(ScrollPhase::MayBegin, 0);
        for (int i = 0; i < 50; ++i) {
            scroll(i ? ScrollPhase::Changed : ScrollPhase::Began, sign * 20);
            if (!stationary(draw()) || slot().viewport.y != 358)
                return fail("A diagram pan moved the outer page");
        }
        scroll(ScrollPhase::Ended, 0);
        for (int i = 0; i < 15; ++i)
            if (!stationary(draw())) return fail("A diagram pan bounced on release");
        const auto expected = sign > 0 ? "Panned up" : "Panned down";
        if (!wait([&]{return app.toolbar().tabs.at(app.toolbar().selected).title == expected;}))
            return fail("Diagram missed wheel input");
    }
    scroll(ScrollPhase::Began, -20, 180);
    scroll(ScrollPhase::Ended, 0, 180);
    if (!wait([&]{return std::abs(slot().viewport.y - 378) < 1;}))
        return fail("Leaving the diagram lost the first page delta");

    // The bottom marker moves with the compositor, even though the document
    // scroll offset is already at its limit and the child view does not move.
    app.executeActiveTabJs("scrollTo(0,document.scrollingElement.scrollHeight)");
    if (!wait([&]{const auto& v = slot().viewport; return v.y + v.height >= v.contentHeight - .5f;}))
        return fail("Missing document edge");
    auto bottomGap = [&] {
        auto result = std::make_shared<float>(-2.f);
        slot().tab->captureLiveFrameFast([result](auto surface, int w, int h) {
            *result = -1;
            std::vector<uint8_t> pixels;
            if (!surface || w <= 0 || h <= 0 || !surface->readPixelsRGBA(pixels) ||
                pixels.size() < size_t(w) * h * 4) return;
            for (int y = h - 1; y >= 0; --y) {
                const size_t i = (size_t(y) * w + w / 2) * 4;
                if (pixels[i + 2] > 175 && pixels[i] < 80) {
                    *result = (h - 1 - y) * 1200.f / w;
                    break;
                }
            }
        });
        wait([&]{return *result != -2;});
        return *result;
    };
    for (int i = 0; i < 12; ++i) draw();
    const float before = bottomGap();
    scroll(ScrollPhase::MayBegin, 0);
    for (int i = 0; i < 14; ++i) {
        scroll(i ? ScrollPhase::Changed : ScrollPhase::Began, -12);
        if (!stationary(draw())) return fail("The shell moved during compositor stretch");
    }
    for (int i = 0; i < 5; ++i) draw();
    const float held = bottomGap();
    scroll(ScrollPhase::Ended, 0);
    for (int i = 0; i < 75; ++i)
        if (!stationary(draw())) return fail("The shell moved during compositor return");
    const float after = bottomGap();
    std::cout << "Compositor bottom gap " << before << " -> " << held << " -> " << after << '\n';
    if (before < 0 || before > 2 || held < 10 || after < 0 || after > 2)
        return fail("Missing native elastic stretch or return");

    // Open an actual image document. A lightbox and an embedded image
    // exercise different wheel handling in Chromium.
    const auto png = dir / "zoom.png";
    DrawList image;
    if (!renderer.captureNextFrameToPNG(png.string()) || !renderer.renderImmediate(image, true))
        return fail("Could not create the image fixture");
    app.navigateActiveTab("file://" + png.string());
    if (!wait([&]{return !app.isActiveWebLoading() && slot().url.ends_with("/zoom.png") &&
                         slot().viewport.height > 0 && slot().viewport.y == 0;}))
        return fail("Image document did not load");
    // Check the actual document before sending any gesture input. The
    // pointer telemetry need not have sampled the image yet.
    auto loaded = std::make_shared<bool>(false);
    Json args;
    args["expression"] = "document.contentType === 'image/png' && document.images[0]?.complete && "
                         "document.images[0].naturalWidth > 0";
    args["returnByValue"] = true;
    slot().tab->requestPageInfo("Runtime.evaluate", args, [loaded](Json result) {
        *loaded = result.get("result").get("value").asBool();
    });
    if (!wait([&]{return *loaded && !slot().viewport.viewportOverlay;}))
        return fail("Expected a standalone image");
    auto contacts = [&](int n) {
        input(InputEvent::GestureContacts, n ? ScrollPhase::Began : ScrollPhase::Ended, 0, 630, n);
    };
    auto pinch = [&](ScrollPhase phase, float mag) { input(InputEvent::Magnify, phase, mag, 630, 2); };
    auto begin = [&](float mag) { contacts(2); pinch(ScrollPhase::Began, mag); };
    auto end = [&]{pinch(ScrollPhase::Ended, 0); contacts(0);};
    // No frame pump between these two contacts. CEF still reports 1x
    // at the second Begin although the first pinch has already zoomed in.
    begin(0);
    for (int i = 0; i < 4; ++i) pinch(ScrollPhase::Changed, .033f);
    end();
    begin(0);
    for (int i = 0; i < 5; ++i) pinch(ScrollPhase::Changed, -.053f);
    pinch(ScrollPhase::Ended, 0);
    const float stretched = draw().w;
    if (app.toolbar().overviewActive || stretched <= 1000 || stretched > 1190)
        return fail("Rapid image reversal lost its stretch or opened the grid");
    for (int i = 0; i < 16; ++i) {
        if (std::abs(draw().w - stretched) > .5f)
            return fail("A split magnify sequence released the image while fingers were down");
    }
    contacts(0);
    const float released = draw().w;
    if (released <= stretched || released > 1195) return fail("The image jumped on release");
    begin(.24f);
    end();
    if (!wait([&]{return slot().viewportScale > 1.06f;}) || draw().w != rest.w || app.toolbar().overviewActive)
        return fail("Regrabbing the spring dropped the first pinch sample");
    std::cout << "Image width " << stretched << " -> " << released << ", new zoom " << slot().viewportScale << '\n';
    return 0;
}
} // namespace safarium
