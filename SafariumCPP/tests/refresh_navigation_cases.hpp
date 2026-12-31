#pragma once

#include "page_tool_cases.hpp"
#include "tab_thumbnail_cache.hpp"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace safarium {

// A real native tab can finish loading a shell long before its feed paints.
// Control the second paint explicitly so this checks every intervening frame.
inline int exerciseRefreshNavigation(SafariumApp& app, const std::filesystem::path& dir, auto draw) {
    using namespace lg;
    auto slot = [&]() -> const auto& { return app.activeWebSlotForTesting(); };
    auto fail = [&](const char* reason) {
        std::cerr << "Refresh navigation: " << reason << " [" << slot().pageTitle
                  << ", loading=" << slot().isLoading << ", held=" << slot().reloadHold
                  << ", scroll=" << slot().viewport.y << ", ready=" << slot().navigationReady
                  << ", height=" << slot().viewport.contentHeight << "]\n";
        return 1;
    };
    auto scroll = [&](ScrollPhase phase, float dy = 0) {
        auto event = InputEvent::signal(InputEvent::Scroll);
        event.x = 530; event.y = 420;
        event.dy = dy; event.precise = true; event.phase = phase;
        app.onInput(event);
    };
    auto click = [&](float y) {
        for (auto type : {InputEvent::MouseMove, InputEvent::MouseDown, InputEvent::MouseUp}) {
            auto event = InputEvent::signal(type);
            event.x = 530; event.y = y; event.clickCount = 1;
            app.onInput(event);
        }
    };
    auto marks = [](const DrawList& frame) {
        return std::count_if(frame.images.begin(), frame.images.end(), [](const auto& im) {
            return im.style.layer == ImageLayer::Backdrop && im.image.width() == 96 &&
                   im.image.height() == 96 && im.frame.w <= 32 && std::abs(im.frame.center().x - 600) < 1;
        });
    };
    auto painted = [](const Image& image, int channel) {
        if (!image) return false;
        auto sample = downscaleThumbnail(image, 72);
        auto pixels = sample.pixels();
        int count = 0;
        for (size_t i = pixels.size() / 8 * 4; i + 3 < pixels.size(); i += 4)
            count += pixels[i + channel] > 170 && pixels[i + 1] < 105;
        return count > int(pixels.size() / 40);
    };
    auto wait = [&](auto predicate) {
        for (int i = 0; i < 280; ++i) if (predicate(draw())) return true;
        return false;
    };
    const auto file = dir / "paint-after-load.html";
    std::ofstream(file) << R"HTML(<!DOCTYPE html>
        <style>
            body {margin:0; background:white}
            header {position:fixed;inset:0 0 auto;height:56px;background:#1a3e52}
            main {height:3500px}
        </style>
        <header></header><main></main>
        <script>
            const reload = performance.getEntriesByType('navigation')[0].type === 'reload';
            const generation = reload ? Number(sessionStorage.refreshGeneration || 0) + 1 : 0;
            let wheels = 0;
            window.addEventListener('wheel', () => ++wheels, {passive:true});
            sessionStorage.refreshGeneration = generation;
            function paint() {
                const color = generation ? '#1d30ed' : '#f32b16';
                document.querySelector('main').style.background =
                    'repeating-linear-gradient(90deg, ' + color + ' 0 42px, #48df7f 42px 84px)';
                document.title = 'ready-' + generation;
            }
            if (reload) document.title = 'waiting-' + generation;
            else paint();
        </script>)HTML";
    app.setReducedMotion(false);
    app.onInput(InputEvent::signal(InputEvent::FocusGained));
    app.navigateActiveTab(testPageURL(file));
    auto settled = [&](const DrawList& frame) {
        return !slot().isLoading && !slot().reloadHold && !marks(frame) &&
               frame.underlayPunchoutRect.w == 1200 && slot().viewport.contentHeight > 2500;
    };
    if (!wait([&](const auto& frame) {
            return settled(frame) && slot().pageTitle == "ready-0" && painted(slot().frame, 0);
        })) return fail("Initial document missing");
    const auto origin = draw().underlayPunchoutRect.y;
    auto pull = [&] {
        scroll(ScrollPhase::MayBegin);
        scroll(ScrollPhase::Began, 48);
        scroll(ScrollPhase::Changed, 480);
        scroll(ScrollPhase::Ended);
    };
    pull();
    scroll(ScrollPhase::MomentumBegan, 120);
    for (int i = 0; i < 5; ++i) scroll(ScrollPhase::MomentumChanged, 66);
    scroll(ScrollPhase::MomentumEnded);
    bool sawSpinner = false;
    int blankFrames = 0;
    for (int i = 0; i < 210 && blankFrames < 50; ++i) {
        const auto frame = draw();
        if (marks(frame) > 1) return fail("Multiple spinners");
        sawSpinner |= marks(frame) == 1;
        if (slot().pageTitle == "ready-0" && !slot().refreshCover) continue;
        if (!slot().reloadHoldFrame || !slot().refreshCover || frame.underlayPunchoutRect.w > 0)
            return fail("Exposed an incomplete document");
        bool covering = false;
        for (const auto& im : frame.images) {
            if (im.style.layer != ImageLayer::Backdrop || im.frame.w < 1199 || im.frame.h < 620) continue;
            covering |= im.image.nativeSurface() && im.image.nativeSurface() == slot().reloadHoldFrame.nativeSurface();
        }
        if (!covering) return fail("Missing outgoing pixels");
        // Start measuring only once a compositor capture of the blank
        // document has arrived. A title can arrive much earlier.
        if (slot().pageTitle == "waiting-1" && !slot().isLoading && slot().frame &&
            (blankFrames || !painted(slot().frame, 0))) ++blankFrames;
    }
    if (!sawSpinner) return fail("No spinner during refresh");
    if (blankFrames < 50) return fail("Empty shell was not captured for 50 frames");
    if (!painted(slot().reloadHoldFrame, 0)) return fail("Missing outgoing frame over the blank feed");
    if (painted(slot().frame, 0)) return fail("Did not observe the new shell below the cover");
    app.executeActiveTabJs("paint()");
    if (!wait([&](const auto& frame) {
            return settled(frame) && slot().pageTitle == "ready-1" &&
                   std::abs(frame.underlayPunchoutRect.y - origin) < .51f && painted(slot().frame, 2);
        })) return fail("Replacement did not appear at the original position");

    pull();
    if (!wait([&](const auto&) {
            return slot().pageTitle == "waiting-2" && !slot().isLoading && slot().refreshCover.has_value();
        })) return fail("Second pull did not start a single reload");
    auto ready = slot().navigationReady;
    auto height = slot().viewport.contentHeight;
    auto committed = slot().reloadHoldCommitted;
    scroll(ScrollPhase::Began, -45);
    scroll(ScrollPhase::Changed, -40);
    scroll(ScrollPhase::Ended);
    if (slot().refreshCover || slot().reloadHoldFrame) return fail("Cover blocked new scroll input");
    if (!wait([&](const auto& frame) { return settled(frame) && slot().viewport.y > 10; })) {
        std::cerr << "Initial ready=" << ready << " height=" << height << " committed=" << committed << '\n';
        app.executeActiveTabJs("document.title = 'wheels-' + wheels + '-y-' + scrollY");
        wait([&](const auto&) { return slot().pageTitle.starts_with("wheels-"); });
        return fail("Scrolling failed to reach the new page");
    }
    app.executeActiveTabJs("scrollTo(0,0); paint()");
    if (!wait([&](const auto& frame) {
            return settled(frame) && slot().pageTitle == "ready-2" && slot().viewport.y <= 1;
        })) return fail("Failed to return to the top");

    // Supersede a pull before the async live frame can arrive.
    const auto next = dir / "superseding-navigation.html";
    std::ofstream(next) << R"HTML(<title>destination</title><body style="height:3000px;background:#2c5366">
        <script>if(performance.getEntriesByType("navigation")[0].type === "reload")
            document.title="unexpected reload";</script>)HTML";
    pull();
    app.navigateActiveTab(testPageURL(next));
    if (!wait([&](const auto& frame) { return settled(frame) && slot().pageTitle == "destination"; }))
        return fail("Navigation lost the race with a pending capture");
    for (int i = 0; i < 40; ++i)
        if (!settled(draw()) || slot().pageTitle != "destination") return fail("Reload leaked to another document");

    // The title, sidebar and recommendations can paint while a video player
    // is still entirely black. Generate video locally for both documents.
    const auto movie = dir / "player-after-load.html";
    std::ofstream(movie) << R"HTML(<!DOCTYPE html>
        <style>
            body {margin:0;height:3000px;background:repeating-linear-gradient(90deg,#363636 0 30px,#ddd 30px 60px)}
            video {display:block;width:100%;height:520px;object-fit:fill;background:#000}
        </style>
        <video id="v" autoplay playsinline muted></video>
        <script>
            const reload = performance.getEntriesByType('navigation')[0].type === 'reload';
            const canvas = document.createElement('canvas'), ctx = canvas.getContext('2d');
            canvas.width = 640; canvas.height = 360;
            function startVideo() {
                setInterval(() => {
                    ctx.fillStyle = reload ? '#1639ee' : '#f22b17';
                    ctx.fillRect(0,0,640,360);
                    ctx.fillStyle = '#fff';
                    ctx.fillRect((performance.now()/4)%600,60,30,260);
                }, 33);
                v.requestVideoFrameCallback(() => document.title = reload ? 'playing-again' : 'playing');
                v.srcObject = canvas.captureStream(30);
            }
            if (reload) document.title = 'empty-player';
            else startVideo();
            let clicks = 0, firstY;
            addEventListener('click', e => {
                if (!clicks++) firstY = e.clientY;
                document.title = 'click-' + clicks + '-' + Math.abs(e.clientY - firstY);
            });
        </script>)HTML";
    app.navigateActiveTab(testPageURL(movie));
    auto playing = [&](const DrawList& frame, const char* title, int channel) {
        if (!settled(frame) || slot().pageTitle != title || !slot().tab->hasPlayableVideo()) return false;
        if (painted(slot().frame, channel)) return true;
        slot().tab->requestBackgroundSnapshot();
        return false;
    };
    if (!wait([&](const auto& frame) { return playing(frame, "playing", 0); }))
        return fail("Video did not start");
    pull();
    if (!wait([&](const auto&) { return slot().pageTitle == "empty-player" && !slot().isLoading; }))
        return fail("Video page did not reload");
    for (int i = 0; i < 45; ++i) {
        auto frame = draw();
        if (!slot().refreshCover || !slot().refreshCover->video || frame.underlayPunchoutRect.w > 0)
            return fail("Exposed empty player over painted recommendations");
    }
    if (!painted(slot().reloadHoldFrame, 0) || painted(slot().frame, 0)) return fail("Lost the last video frame");
    app.executeActiveTabJs("startVideo()");
    if (!wait([&](const auto& frame) { return playing(frame, "playing-again", 2); }))
        return fail("Replacement player did not appear");
    const float contentTop = origin + slot().tab->nativeTopContentInset();
    click(contentTop + 200);
    if (!wait([&](const auto&) { return slot().pageTitle == "click-1-0"; }))
        return fail("Click did not reach video");
    scroll(ScrollPhase::Began, 64);
    auto offset = draw().underlayPunchoutRect.y - contentTop;
    if (offset < 40) return fail("Missing partial pull");
    click(contentTop + 200 + offset);
    if (!wait([&](const auto&) { return slot().pageTitle.starts_with("click-2-"); }) ||
        (slot().pageTitle != "click-2-0" && slot().pageTitle != "click-2-1"))
        return fail("Click missed displaced content");
    scroll(ScrollPhase::Cancelled);
    if (!wait(settled)) return fail("Failed to dismiss partial pull");

    return 0;
}

constexpr int refreshTestWidth = 894, refreshTestHeight = 1080;
inline int exerciseRefreshFade(SafariumApp& app, lg::Renderer& renderer,
                               const std::filesystem::path& dir, auto draw) {
    using namespace lg;
    auto slot = [&]() -> const auto& { return app.activeWebSlotForTesting(); };
    auto fail = [&](const char* reason) {
        std::cerr << "Refresh fade: " << reason << " [" << slot().pageTitle
                  << ", held=" << slot().reloadHold << ", y=" << slot().viewport.y
                  << ", background=" << slot().pageBackground.x << "]\n";
        return 1;
    };
    auto scroll = [&](ScrollPhase phase, float dy = 0) {
        auto event = InputEvent::signal(InputEvent::Scroll);
        event.x = 510; event.y = 420;
        event.dy = dy; event.precise = true; event.phase = phase;
        app.onInput(event);
    };
    auto vivid = [](const Image& image) {
        auto thumb = downscaleThumbnail(image, 72);
        auto pixels = thumb.pixels();
        int count = 0;
        for (size_t i = 0; i + 3 < pixels.size(); i += 4)
            count += pixels[i] > 170 && pixels[i + 1] < 105;
        return count > int(pixels.size() / 40);
    };
    auto wait = [&](auto predicate) {
        for (int i = 0; i < 250; ++i) if (predicate(draw())) return true;
        return false;
    };
    // On a dark page the new document can report the default white canvas
    // while still fading its content in. Even a low-opacity feed has edges.
    const auto fade = dir / "dark-reload.html";
    std::ofstream(fade) << R"HTML(<!DOCTYPE html>
        <style>
            body {margin:0}
            main {height:3200px;background:#2e2e30}
            article {height:3200px}
            header {height:140px;background:#46464a}
            aside {height:260px;background:#030303;width:60%;margin:auto}
            section {height:2800px;background:repeating-linear-gradient(90deg,#f32511 0 42px,#50d793 42px 84px)}
        </style>
        <main><article><header></header><aside></aside><section></section></article></main>
        <script>
            const content = document.querySelector("article");
            function reveal() {
                document.body.style.background = '#2e2e30';
                content.style.opacity = 1;
                document.title = 'dark-ready';
            }
            if (performance.getEntriesByType('navigation')[0].type === 'reload') {
                document.body.style.background = 'white';
                content.style.opacity = .24;
                document.title = 'fading';
            } else reveal();
        </script>)HTML";
    app.setViewport(refreshTestWidth, refreshTestHeight);
    renderer.resize(2 * refreshTestWidth, 2 * refreshTestHeight, 2);
    app.onInput(InputEvent::signal(InputEvent::FocusGained));
    app.navigateActiveTab(testPageURL(fade));
    auto darkReady = [&](const DrawList& frame) {
        return !slot().isLoading && !slot().reloadHold && frame.underlayPunchoutRect.w == refreshTestWidth &&
               slot().pageTitle == "dark-ready" && slot().viewport.contentHeight > 2500 &&
               slot().pageBackground.w && slot().pageBackground.x < .25f && vivid(slot().frame);
    };
    if (!wait(darkReady)) return fail("Dark page missing");
    const auto origin = draw().underlayPunchoutRect.y + slot().tab->nativeTopContentInset();
    auto gapHeight = [&](const DrawList& frame) {
        for (const auto& im : frame.images) {
            if (im.style.layer != ImageLayer::Backdrop || im.image.width() != 96 ||
                im.image.height() != 96 || im.frame.w > 32 || !im.afterRects) continue;
            const auto& gap = frame.backdropRects.at(im.afterRects - 1);
            if (gap.w != refreshTestWidth || std::abs(gap.y - origin) > .51f ||
                std::max({gap.fillColor.x, gap.fillColor.y, gap.fillColor.z}) > .28f) return -1.f;
            return gap.h;
        }
        return 0.f;
    };
    auto renderedCorrectly = [&](const DrawList& frame, float gap) {
        const auto shot = dir / "refresh-gap.png";
        if (!renderer.captureNextFrameToPNG(shot.string()) || !renderer.renderImmediate(frame, true)) return false;
        const auto image = loadImageFile(shot);
        if (image.width() != 2 * refreshTestWidth || image.height() != 2 * refreshTestHeight) return false;
        auto row = [&](float y) {
            const size_t start = size_t(y * image.height() / refreshTestHeight) * image.width() * 4;
            return image.pixels().subspan(start, image.width() * 4);
        };
        auto canvas = row(origin + gap / 2);
        auto page = row(origin + gap + 490);
        int bright = 0, red = 0;
        for (size_t x = 0; x < page.size(); x += 4) {
            bright += canvas[x] > 100 && canvas[x + 1] > 100;
            red += page[x] > 170 && page[x + 1] < 105;
        }
        // Exclude the bright strokes of the indicator itself.
        if (bright >= image.width() / 12 || red <= image.width() / 4) {
            std::cerr << "Gap height " << gap << ", bright pixels " << bright << ", red pixels " << red << '\n';
            return false;
        }
        return true;
    };
    enum class Case { normal, reverse, repeatAndScroll };
    for (auto test : {Case::normal, Case::reverse, Case::repeatAndScroll}) {
        const auto previous = slot().navigationRevision;
        scroll(ScrollPhase::MayBegin);
        scroll(ScrollPhase::Began, 48);
        scroll(ScrollPhase::Changed, 2900);
        if (test == Case::reverse) scroll(ScrollPhase::Changed, -2);
        scroll(ScrollPhase::Ended);
        scroll(ScrollPhase::MomentumBegan, 90);
        if (test == Case::reverse) scroll(ScrollPhase::MomentumChanged, -1);
        scroll(ScrollPhase::MomentumEnded);
        int dimFrames = 0;
        bool sampled = false, caught = false;
        for (int i = 0; i < 180 && dimFrames < 65; ++i) {
            const auto frame = draw();
            const float gap = gapHeight(frame);
            if (gap < 0) return fail("White canvas flashed behind a dark pull");
            if (slot().navigationRevision == previous || slot().pageTitle != "fading" ||
                slot().pageBackground.x < .9f) continue;
            if (!slot().refreshCover || frame.underlayPunchoutRect.w > 0)
                return fail("Revealed a dim incoming document");
            if (test == Case::reverse && !caught && gap > 8) {
                scroll(ScrollPhase::MayBegin);
                scroll(ScrollPhase::Began, 45);
                scroll(ScrollPhase::Changed, 85);
                scroll(ScrollPhase::Ended);
                if (!slot().refreshCover) return fail("Catching the moving gap uncovered the fade");
                caught = true;
            }
            if (test == Case::repeatAndScroll && gap > 8) {
                scroll(ScrollPhase::Began, -45);
                scroll(ScrollPhase::Changed, -40);
                scroll(ScrollPhase::Ended);
                if (slot().refreshCover || gapHeight(draw()) <= 0) return fail("Lost the gap on scroll handoff");
                if (!wait([&](const auto& f) { return slot().viewport.y > 10 && gapHeight(f) == 0; }))
                    return fail("New scroll did not reach the replacement page");
                break;
            }
            if (!vivid(slot().frame)) ++dimFrames;
            if (!sampled && gap > 8) {
                if (!renderedCorrectly(frame, gap)) return fail("Bright gap or missing page in Metal frame");
                sampled = true;
            }
        }
        if (test == Case::repeatAndScroll) {
            if (slot().viewport.y <= 10) return fail("Missed the interrupted refresh");
        } else if (!sampled || dimFrames < 65 || !vivid(slot().reloadHoldFrame)) {
            return fail("Did not observe the outgoing frame over the fade");
        }
        if (test == Case::reverse) {
            if (!caught || slot().navigationRevision != previous + 1)
                return fail("Catching the original pull did not preserve a single load");
            continue; // Pull again before the previous fade completes.
        }
        app.executeActiveTabJs("scrollTo(0,0); reveal()");
        if (!wait(darkReady)) return fail("Did not reveal fully painted dark page");
    }
    return 0;
}
} // namespace safarium
