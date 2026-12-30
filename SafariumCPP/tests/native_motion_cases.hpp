#pragma once

#include "safarium_app.hpp"
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>

lg::Rect nativeTabWindowRect(uintptr_t handle);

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
    // Real mouse events have no touch begin/end. Check the visible spinner,
    // a real reload and both directions of the animated history handoff.
    const auto pullPage = dir / "wheel-pull.html";
    const auto nextPage = dir / "wheel-next.html";
    std::ofstream(pullPage) << R"HTML(<!doctype html><title>Wheel</title>
        <body style="height:3600px;background:linear-gradient(red,blue)">
        <script>if (performance.getEntriesByType("navigation")[0].type === "reload") {
            sessionStorage.wheelReloads = Number(sessionStorage.wheelReloads || 0) + 1;
            document.title = "Reloaded " + sessionStorage.wheelReloads;
        }</script>)HTML";
    std::ofstream(nextPage) << R"HTML(<!doctype html><title>Next</title><body style='background:green'>
        <script>if (performance.getEntriesByType("navigation")[0].type === "reload")
            document.title = "Unexpected reload";</script>)HTML";
    auto title = [&]{return app.toolbar().tabs.at(app.toolbar().selected).title;};
    app.navigateActiveTab("file://" + pullPage.string());
    if (!wait([&]{return title() == "Wheel" && slot().viewport.contentHeight > 3000;}))
        return fail("Mouse pull fixture did not load");
    auto mouse = InputEvent::signal(InputEvent::Scroll);
    mouse.x = 500; mouse.y = 380; mouse.dy = 12;
    app.executeActiveTabJs("scrollTo(0,12)");
    if (!wait([&]{return slot().viewport.y == 12;})) return fail("Could not stage mouse approach");
    app.onInput(mouse);
    if (!wait([&]{return slot().viewport.y == 0;})) return fail("Mouse did not reach the top");
    const float startY = draw().y;
    app.onInput(mouse);
    float lastY = startY;
    int advances = 0;
    for (int i = 0; i < 5; ++i) {
        const float y = draw().y;
        if (y > lastY + .5f) ++advances;
        lastY = y;
    }
    if (advances < 3) return fail("Mouse pull did not advance the native page between ticks");
    DrawList pullFrame;
    app.buildDrawList(pullFrame, renderer);
    const bool spinner = std::any_of(pullFrame.images.begin(), pullFrame.images.end(), [](const auto& image) {
        return image.style.layer == ImageLayer::Backdrop && image.image.width() == 96 &&
               std::abs(image.frame.w - PullRefreshController::spinnerSize) < .1f;
    });
    if (!spinner) return fail("Continued mouse input at the top showed no pull spinner");
    for (int i = 0; i < 2; ++i) { draw(); app.onInput(mouse); }
    if (!wait([&]{return title() == "Reloaded 1" && !app.isActiveWebLoading();}))
        return fail("Releasing the mouse pull did not reload");
    for (int i = 0; i < 80; ++i) draw();
    for (int i = 0; i < 4; ++i) app.onInput(mouse);
    auto reload = InputEvent::signal(InputEvent::KeyDown);
    reload.cmd = true;
    reload.ch = 'r';
    app.onInput(reload);
    if (!wait([&]{return title() == "Reloaded 2" && !app.isActiveWebLoading();}))
        return fail("Explicit reload did not take over the pending pull");
    for (int i = 0; i < 45; ++i) draw();
    if (title() != "Reloaded 2") return fail("The old wheel timer fired a second reload");
    for (int i = 0; i < 4; ++i) app.onInput(mouse);
    app.navigateActiveTab("file://" + nextPage.string());
    if (!wait([&]{return title() == "Next" && app.toolbar().canGoBack;}))
        return fail("Mouse navigation fixture did not load");
    mouse.shift = true;
    for (bool back : {true, false}) {
        for (int i = 0; i < 45; ++i) draw();
        if (back && title() != "Next") return fail("The old wheel timer reloaded the destination");
        mouse.dy = back ? 12 : 0;
        mouse.dx = back ? 0 : -12;
        const auto from = title();
        auto displacement = [&] {
            DrawList frame;
            app.buildDrawList(frame, renderer);
            for (const auto& image : frame.images) {
                if (image.style.layer != ImageLayer::Backdrop || image.image.height() != 1 ||
                    image.image.width() != SwipeNavigationController::edgeShadowWidth) continue;
                return back ? image.frame.right() : 1200.f - image.frame.right();
            }
            return 0.f;
        };
        app.onInput(mouse);
        for (int i = 0; i < 10; ++i) draw();
        const float first = displacement();
        if (title() != from || first < 80 || first > 150) return fail("One notch did not hold a partial preview");
        for (int i = 0; i < 35; ++i) draw();
        if (title() != from || displacement() != 0) return fail("A single notch changed history");
        float previous = 0;
        for (int i = 0; i < 4; ++i) {
            app.onInput(mouse);
            for (int j = 0; j < 8; ++j) draw();
            const float distance = displacement();
            if (title() != from || distance < previous + 70 || distance > previous + 150)
                return fail("Shift wheel history edge did not follow each notch");
            previous = distance;
        }
        mouse.dx *= -1; mouse.dy *= -1;
        app.onInput(mouse);
        for (int j = 0; j < 8; ++j) draw();
        const float reversed = displacement();
        if (reversed <= 0 || reversed >= previous - 60 || title() != from)
            return fail("Turning back did not retract the history preview");
        std::cout << "Shift wheel " << (back ? "Back" : "Forward") << " travel "
                  << first << " -> " << previous << " -> " << reversed << std::endl;
        if (!wait([&]{return title() == (back ? "Wheel" : "Next") && !app.isActiveWebLoading() &&
                            draw().w == 1200;}))
            return fail(back ? "Shift wheel Back failed" : "Shift wheel Forward failed");
    }
    std::cout << "Mouse pull spinner, reload and Shift wheel Back/Forward passed" << std::endl;
    for (int i = 0; i < 45; ++i) draw();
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
    if (!wait([&]{return slot().tab->hasNativeChildView() && draw().w == 1200;}))
        return fail("Missing native surface");
    const auto rest = draw();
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

    // Check bounded travel separately from elasticity. One physical notch
    // should visit intermediate positions and preserve the supplied distance.
    auto detent = InputEvent::signal(InputEvent::Scroll);
    detent.x = 180; detent.y = 420; detent.dy = -12;
    auto glide = [&](int ticks) {
        const float from = slot().viewport.y;
        float previous = from;
        int moves = 0;
        float atRelease = from;
        auto last = std::chrono::steady_clock::now();
        for (int i = 0; i < 150; ++i) {
            if (i % 3 == 0 && i / 3 < ticks) {
                app.onInput(detent);
                last = std::chrono::steady_clock::now();
            }
            if (!stationary(draw())) return false;
            const float y = slot().viewport.y;
            if (y < previous - .1f || y > from + 80 * ticks) return false;
            if (y > previous + .1f) ++moves;
            previous = y;
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - last).count();
            if (elapsed < .18) atRelease = y;
            if (elapsed > (ticks == 1 ? .52 : 1.25)) break;
        }
        const float distance = previous - from;
        std::cout << "Wheel " << ticks << " ticks: " << moves << " moves, "
                  << distance << " points, " << previous - atRelease << " after 180 ms" << std::endl;
        if (std::abs(distance - ticks * 40.f) > 1) return false;
        if (ticks == 1) return moves >= 4;
        return moves >= 10 && previous - atRelease > 3;
    };
    if (!glide(1) || !glide(3)) return fail("Wheel lost precision or flick momentum");

    // The page can cancel the whole burst. A change of input before
    // the next frame must discard the tail instead of moving the page later.
    const float stop = slot().viewport.y;
    detent.x = 630; detent.y = 175;
    app.onInput(detent);
    for (int i = 0; i < 42; ++i) draw();
    if (slot().viewport.y != stop) return fail("Glide escaped a wheel-cancelling diagram");
    detent.x = 180; detent.y = 420;
    app.onInput(detent);
    scroll(ScrollPhase::Began, 20, 180);
    scroll(ScrollPhase::Ended, 0, 180);
    for (int i = 0; i < 22; ++i) draw();
    if (std::abs(slot().viewport.y - (stop - 20)) > 1) return fail("Glide continued after trackpad takeover");
    app.onInput(detent);
    auto click = InputEvent::signal(InputEvent::MouseDown);
    click.x = 180; click.y = 420;
    app.onInput(click);
    click.type = InputEvent::MouseUp;
    app.onInput(click);
    for (int i = 0; i < 22; ++i) draw();
    if (std::abs(slot().viewport.y - (stop - 20)) > 1) return fail("Glide continued after a click");

    // The bottom marker moves with the compositor, even though the document
    // scroll offset is already at its limit and the child view does not move.
    app.executeActiveTabJs("scrollTo(0,document.scrollingElement.scrollHeight)");
    if (!wait([&]{const auto& v = slot().viewport; return v.y + v.height >= v.contentHeight - .5f;}))
        return fail("Missing document edge");
    auto edgeGap = [&](bool top = false) {
        auto result = std::make_shared<float>(-2.f);
        slot().tab->captureLiveFrameFast([result, top](auto surface, int w, int h) {
            *result = -1;
            std::vector<uint8_t> pixels;
            if (!surface || w <= 0 || h <= 0 || !surface->readPixelsRGBA(pixels) ||
                pixels.size() < size_t(w) * h * 4) return;
            for (int distance = 0; distance < h; ++distance) {
                const int y = top ? distance : h - 1 - distance;
                const size_t i = (size_t(y) * w + w / 2) * 4;
                if (pixels[i + 2] > 175 && pixels[i] < 80) {
                    *result = distance * 1200.f / w;
                    break;
                }
            }
        });
        wait([&]{return *result != -2;});
        return *result;
    };
    for (int i = 0; i < 12; ++i) draw();
    const float before = edgeGap();
    scroll(ScrollPhase::MayBegin, 0);
    for (int i = 0; i < 14; ++i) {
        scroll(i ? ScrollPhase::Changed : ScrollPhase::Began, -12);
        if (!stationary(draw())) return fail("The shell moved during compositor stretch");
    }
    for (int i = 0; i < 5; ++i) draw();
    const float held = edgeGap();
    scroll(ScrollPhase::Ended, 0);
    for (int i = 0; i < 75; ++i)
        if (!stationary(draw())) return fail("The shell moved during compositor return");
    const float after = edgeGap();
    std::cout << "Compositor bottom gap " << before << " -> " << held << " -> " << after << '\n';
    if (before < 0 || before > 2 || held < 10 || after < 0 || after > 2)
        return fail("Missing native elastic stretch or return");

    // Supply the same 160-point burst for the edge test regardless of
    // desktop speed. Verify the compositor moves and releases by itself.
    for (int i = 0; i < 4; ++i) {
        app.onInput(detent);
        if (!stationary(draw())) return fail("Mouse wheel moved the native container");
    }
    for (int i = 0; i < 3; ++i) draw();
    const float wheelGap = edgeGap();
    for (int i = 0; i < 80; ++i) draw();
    const float settledGap = edgeGap();
    std::cout << "Mouse wheel bottom gap " << after << " -> " << wheelGap << " -> " << settledGap << '\n';
    if (wheelGap < 10 || settledGap < 0 || settledGap > 2)
        return fail("Mouse wheel did not stretch and release the native document");

    // Hit the top from inside the page, both under the fingers and in a fling.
    // Late scrollY telemetry must not start a second spring around the child.
    app.executeActiveTabJs("document.body.insertAdjacentHTML('beforeend',"
        "'<header style=\"position:fixed;inset:0 0 auto;height:56px;background:blue\"></header>')");
    for (bool momentum : {false, true}) {
        app.executeActiveTabJs("scrollTo(0,194)");
        if (!wait([&]{ return slot().viewport.y == 194; })) return fail("Missing top approach");
        for (int i = 0; i < 8; ++i) draw();
        scroll(ScrollPhase::MayBegin, 0, 180);
        scroll(ScrollPhase::Began, 36, 180);
        draw();
        if (momentum) {
            scroll(ScrollPhase::Ended, 0, 180);
            scroll(ScrollPhase::MomentumBegan, 64, 180);
        }
        float shell = 0;
        for (int i = 0; i < 9; ++i) {
            scroll(momentum ? ScrollPhase::MomentumChanged : ScrollPhase::Changed, 64, 180);
            shell = std::max(shell, draw().y - rest.y);
        }
        const float gap = edgeGap(true);
        scroll(momentum ? ScrollPhase::MomentumEnded : ScrollPhase::Ended, 0, 180);
        for (int i = 0; i < 75; ++i) shell = std::max(shell, draw().y - rest.y);
        // Chromium's last capture may still show the stretched header even
        // though scrollY and the live page have both returned to zero.
        // Start Back before edgeGap() forces a new capture.
        const auto handle = slot().tab->nativeChildViewHandle();
        const auto beforeSwipe = nativeTabWindowRect(handle);
        auto back = InputEvent::signal(InputEvent::Scroll);
        back.x = 180; back.y = 420; back.precise = true;
        back.phase = ScrollPhase::Began;
        back.dx = 80;
        app.onInput(back);
        DrawList first;
        app.buildDrawList(first, renderer);
        const auto moving = nativeTabWindowRect(handle);
        if (first.underlayPunchoutRect.x != 80 || first.underlayPunchoutRect.right() != 1200 ||
            moving.x != beforeSwipe.x + 80 || moving.y != beforeSwipe.y || moving.h != beforeSwipe.h)
            return fail("Back after top rebound did not preserve the live page position");
        if (!wait([&]{ return draw().w == 0; }, 50))
            return fail("Back did not switch to a fresh swipe capture");
        DrawList drag;
        app.buildDrawList(drag, renderer);
        bool aligned = false;
        for (const auto& cmd : drag.images) {
            if (cmd.style.layer != ImageLayer::Backdrop || cmd.frame.x != 80 || cmd.frame.w != 1200) continue;
            std::vector<uint8_t> row;
            if (!cmd.image.readTopRowsRGBA(1, row) || row.size() < size_t(cmd.image.width()) * 4) continue;
            const size_t mid = size_t(cmd.image.width() / 2) * 4;
            aligned = row[mid + 2] > 175 && row[mid] < 80;
        }
        if (!aligned) return fail("Back replayed the gap above the blue header");
        back.phase = ScrollPhase::Cancelled;
        back.dx = 0;
        app.onInput(back);
        if (!wait([&]{ return stationary(draw()); }, 40))
            return fail("Cancelled Back did not restore the live page");
        const float settled = edgeGap(true);
        std::cout << "Top momentum=" << momentum << " shell=" << shell << " native=" << gap
                  << " -> " << settled << std::endl;
        if (shell > .5f || gap < 4 || settled < 0 || settled > 2 || slot().viewport.y != 0)
            return fail("Native top stretch must return without a second shell bounce");
    }

    // Pan within a zoomed page. The dark fixed bar slides into the visual
    // viewport from above while the document remains well below its origin.
    renderer.resize(2400, 1600, 2);
    app.executeActiveTabJs("document.getElementById('diagram').remove();"
        "document.querySelector('header').style.background='#191919';"
        "document.body.style.background='linear-gradient(90deg,#eee 50%,#2486ee 50%)';scrollTo(0,800)");
    if (!wait([&]{ return slot().viewport.y == 800 && slot().viewport.fixedHeaderHeight == 56; }))
        return fail("Missing fixed bar before zoom");
    for (int i = 0; i < 15; ++i) draw();
    input(InputEvent::Magnify, ScrollPhase::Began, 0);
    for (int i = 0; i < 10; ++i) {
        input(InputEvent::Magnify, ScrollPhase::Changed, .05f);
        draw();
    }
    input(InputEvent::Magnify, ScrollPhase::Ended, 0);
    if (!wait([&]{return slot().viewport.scale > 1.4f && !slot().viewport.pinching;}))
        return fail("Missing magnified viewport");
    for (int i = 0; i < 14; ++i) draw();
    bool partial = false, full = false, departed = false, leaked = false;
    const float initialX = slot().viewport.x;
    float maxPan = 0;
    for (int i = 0; i < 30; ++i) {
        auto pan = InputEvent::signal(InputEvent::Scroll);
        pan.x = 630; pan.y = 420; pan.precise = true;
        pan.phase = i ? ScrollPhase::Changed : ScrollPhase::Began;
        pan.dx = i < 18 ? 5 : -5;
        pan.dy = i < 18 ? 19 : -19;
        app.onInput(pan);
        draw();
        draw();
        const auto& v = slot().viewport;
        maxPan = std::max(maxPan, std::abs(v.x - initialX));
        partial |= v.fixedHeaderHeight > 1 && v.fixedHeaderHeight < 55;
        full |= v.fixedHeaderHeight >= 55;
        departed |= full && v.fixedHeaderHeight == 0;
        DrawList frame;
        app.buildDrawList(frame, renderer);
        const auto shot = dir / "zoom-pan.png";
        if (!renderer.captureNextFrameToPNG(shot.string()) || !renderer.renderImmediate(frame, true))
            return fail("Cannot render zoomed glass");
        const auto img = loadImageFile(shot);
        if (!img) return fail("Cannot read zoomed glass");
        const auto px = img.pixels();
        const auto* left = px.data() + (8 * img.width() + img.width() / 4) * 4;
        const auto* right = left + img.width() * 2;
        std::cout << "Zoom pan " << v.y << " header=" << v.fixedHeaderHeight << " left=" << int(left[0])
                  << " right=" << int(right[0]) << "," << int(right[2]) << std::endl;
        leaked |= !frame.toolbarReflections.empty() || std::none_of(frame.glassMain.begin(), frame.glassMain.end(),
            [](const auto& g) { return g.toolbarSurface && g.refractionHeight == 0.f && g.refractionAmount == 0.f; });
    }
    scroll(ScrollPhase::Ended, 0);
    if (!partial || !full || !departed || maxPan < 10) return fail("Missing diagonal reversal over the fixed bar");
    if (leaked) return fail("Panning replaced the standard toolbar material");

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
