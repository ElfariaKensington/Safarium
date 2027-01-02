#include "../resources/fonts/ui_fonts.hpp"
#include "page_tool_cases.hpp"
#include "page_feedback_cases.hpp"
#include "reader_cases.hpp"
#include "favicon_cases.hpp"
#include "app_link_cases.hpp"
#include "profile_data_cases.hpp"
#include "trackpad_replay.hpp"
#include "system_wheel.hpp"
#include "wheel_glide.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#ifdef _WIN32
#include "include/cef_version_info.h"
#include <ole2.h>
#else
#include <unistd.h>
#endif

using namespace safarium;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

static int checkGestures(SafariumApp& app, lg::Renderer& renderer, const fs::path& root) {
    app.settingsStore().data().refractiveGlassToolbar = true;
    app.setViewport(1000, 720);
    const bool restoredHistory = std::getenv("SAFARIUM_TEST_RESTORED_HISTORY") != nullptr;
    if (restoredHistory) app.settingsStore().data().restoreSessionOnLaunch = true;
    app.openInitialTabs(restoredHistory);
    if (std::getenv("SAFARIUM_TEST_PAGE_FEEDBACK")) {
        return exercisePageFeedback(app, root, [&] {
            pumpTestPage();
            app.tick(1.f / 120.f);
            lg::DrawList frame;
            app.buildDrawList(frame, renderer);
            return frame;
        });
    }
    lg::DrawList frame;
    auto tick = [&](int count) {
        for (int i = 0; i < count; ++i) {
            app.tick(1.f / 120.f);
            frame.clear();
            app.buildDrawList(frame, renderer);
            pumpTestPage();
        }
    };
    auto current = [&]() -> const auto& { return app.toolbar().tabs.at(app.toolbar().selected); };
    auto fail = [&](const char* message) {
        std::cerr << message << " (page title: " << current().title << ")\n";
        return 1;
    };
    auto waitFor = [&](const char* title) {
        const auto deadline = std::chrono::steady_clock::now() + 20s;
        while (std::chrono::steady_clock::now() < deadline) {
            tick(1);
            if (app.hasActiveWebFrame() && !app.isActiveWebLoading() && current().title == title)
                return true;
        }
        return false;
    };
    auto pageFrame = [&] {
        lg::Rect rect{};
        for (const auto& image : frame.images)
            if (image.style.layer == lg::ImageLayer::Backdrop && image.frame.w > 450 && image.frame.h > 330)
                rect = image.frame;
        return rect;
    };
    auto wheel = lg::InputEvent::signal(lg::InputEvent::Scroll);
    wheel.x = 500;
    wheel.y = 350;
#ifdef _WIN32
    wheel.dy = -1;
#else
    wheel.dy = -42;
#endif
#ifdef __linux__
    app.setViewport(1000, 400);
    auto favoritesY = [&] {
        tick(1);
        for (const auto& text : frame.texts)
            if (text.text == "Favorites") return text.y;
        return -1000.f;
    };
    const float atRest = favoritesY();
    auto glide = [&](const auto& event, float target) {
        const auto deadline = std::chrono::steady_clock::now() + 600ms;
        float previous = favoritesY();
        app.onInput(event);
        int moves = 0;
        while (std::chrono::steady_clock::now() < deadline) {
            const float y = favoritesY();
            if (std::abs(y - previous) > .1f) ++moves;
            previous = y;
        }
        return moves >= 3 && std::abs(previous - target) < .5f;
    };
    if (atRest < 0 || !glide(wheel, atRest + systemWheelPoints(0, wheel.dy, 400).y * WheelGlide::baseSpeed))
        return fail("One X11 click should glide the desktop distance on the Start Page");
    auto up = wheel;
    up.dy = 42;
    if (!glide(up, atRest)) return fail("Start Page wheel reversal did not return to rest");
    app.setViewport(1000, 720);
#endif
    auto replay = [&](const char* spec, bool pinch = false, bool cancel = false,
                      std::initializer_list<int> wheelAt = {}) {
        const lg::Rect target{0, 60, 1000, 660};
        auto sequence = (pinch ? trackpadPinchEvents : trackpadScrollEvents)(spec, target).value();
        if (cancel) sequence.events.back().phase = lg::ScrollPhase::Cancelled;
        lg::Rect held{};
        for (int i = 0; i < int(sequence.events.size()); ++i) {
            auto& event = sequence.events[i];
            if (pinch) {
                event.precise = true;
                event.contactCount = 2;
                event.contactSource = lg::GestureContactSource::GestureParticipants;
            }
            app.onInput(event);
            tick(1);
            if (std::find(wheelAt.begin(), wheelAt.end(), i) != wheelAt.end()) {
                app.onInput(wheel);
                tick(1);
            }
            if (event.phase == lg::ScrollPhase::Changed) held = pageFrame();
        }
        return held;
    };

    if (restoredHistory) {
        const auto list = root / "list.html", video = root / "video.html";
        auto writePage = [&](const fs::path& file, int shade) {
            std::ofstream(file) << "<!doctype html><title>" << file.stem().string()
                << "</title><body style='height:100vh;background:linear-gradient(rgb("
                << shade << "," << shade << "," << shade << "),#888)'>";
        };
        auto visible = [&](int shade, int side) {
            // CEF's backing scale depends on the platform and display DPI.
            const int width = app.activeWebFrameWidth(), height = app.activeWebFrameHeight();
            if (width < 1000 || height < 600) return false;
            for (const auto& cmd : frame.images) {
                if (cmd.style.layer != lg::ImageLayer::Backdrop || cmd.image.width() != width || cmd.image.height() != height ||
                    (side == 0 ? std::abs(cmd.frame.x) > 1 : side * cmd.frame.x <= 0)) continue;
                // The empty first paint and the list's top edge are both white.
                if (!isMeaningfulThumbnailFrame(cmd.image)) continue;
                std::vector<uint8_t> row;
                if (cmd.image.readTopRowsRGBA(1, row) && !row.empty() && std::abs(int(row[0]) - shade) <= 5) return true;
            }
            return false;
        };
        auto painted = [&](const char* title, int shade) {
            if (!waitFor(title)) return false;
            for (int i = 0; i < 240; ++i) {
                tick(1);
                if (visible(shade, 0)) return true;
            }
            return false;
        };
        writePage(list, 255);
        writePage(video, 17);
        app.navigateActiveTab(testPageURL(list));
        if (!painted("list", 255)) return fail("Initial list did not paint");
        app.navigateActiveTab(testPageURL(video));
        if (!painted("video", 17)) return fail("Initial video did not paint");
        app.saveSession();
        app.clearThumbnailMemoryCache();
        if (!app.browserProfile()->tabGroups.load()) return fail("Session did not load");
        app.openInitialTabs(true);
        if (!painted("video", 17)) return fail("Video did not restore");
        // A held preview can outlive load end. Give every new document a
        // different shade so only a live paint can start the next swipe.
        struct Visit { bool back; int expected, live; };
        for (auto [back, expected, live] : {Visit{true, 255, 187}, Visit{false, 17, 51},
                                          Visit{true, 187, 221}, Visit{false, 51, 85}}) {
            writePage(back ? list : video, live);
            replay(back ? "swipe 62 12 0" : "swipe -62 12 0");
            if (!visible(expected, back ? -1 : 1)) {
                std::cerr << "Expected shade " << expected << " at " << app.activeWebFrameWidth() << "x" << app.activeWebFrameHeight()
                          << ", back " << app.toolbar().canGoBack << " forward " << app.toolbar().canGoForward << '\n';
                return fail("Wrong full-size restored history preview");
            }
            std::cout << "Restored " << (back ? "back" : "forward") << " preview matched the "
                      << app.activeWebFrameWidth() << " px viewport and expected content\n";
            if (!painted(back ? "list" : "video", live)) return fail("Restored destination did not paint");
        }
        return 0;
    }

    for (auto name : {"first", "second"})
        std::ofstream(root / (std::string(name) + ".html")) << "<!doctype html><title>" << name
            << "</title><body style='margin:0;height:4400px;background:linear-gradient(red,blue)'>";
    auto first = testPageURL(root / "first.html");
    auto second = testPageURL(root / "second.html");
    app.navigateActiveTab(first);
    if (!waitFor("first")) return fail("First page failed to load");
    tick(45);
    const auto resting = pageFrame();
    // One Win32 detent or one X11 Button5 should stretch the bottom edge
    // and return without a separate mouse-up or touch-end event.
    app.executeActiveTabJs("scrollTo(0,document.scrollingElement.scrollHeight)");
    tick(45);
    app.onInput(wheel);
    const auto stretchDeadline = std::chrono::steady_clock::now() + 350ms;
    do { tick(1); } while (pageFrame().y >= resting.y - 5 &&
                           std::chrono::steady_clock::now() < stretchDeadline);
    const auto stretched = pageFrame();
    if (stretched.w <= 0 || stretched.y >= resting.y - 5)
        return fail("Mouse wheel did not stretch the bottom edge");
    const auto releaseDeadline = std::chrono::steady_clock::now() + 2s;
    while (std::abs(pageFrame().y - resting.y) > .5f &&
           std::chrono::steady_clock::now() < releaseDeadline) tick(1);
    if (std::abs(pageFrame().y - resting.y) > .5f) return fail("Mouse wheel stretch did not settle");
    app.executeActiveTabJs("scrollTo(0,0)");
    tick(45);
    // A renderer restart can look like a successful return to 1x. Only the
    // original document will still have this variable and the wheel listener.
    app.executeActiveTabJs("window.wheels = 0; addEventListener('wheel', e => {"
                           "if (!e.ctrlKey && e.deltaY > 0) { ++window.wheels; window.stepY = e.deltaY; }"
                           "}, {passive:true}); document.title='listening'");
    if (!waitFor("listening")) return fail("Wheel listener did not start");
    // A single detent keeps the platform's distance but spans many frames.
    const float distance = -systemWheelPoints(0, wheel.dy, resting.h).y * WheelGlide::baseSpeed;
    app.onInput(wheel);
    const auto glideDeadline = std::chrono::steady_clock::now() + 650ms;
    while (std::chrono::steady_clock::now() < glideDeadline) tick(1);
    app.executeActiveTabJs("document.title = window.wheels >= 3 && Math.abs(scrollY - " +
                           std::to_string(distance) + ") <= 1 ? 'one step' : 'wrong wheel units'");
    if (!waitFor("one step")) return fail("Discrete wheel jumped or lost its platform distance");
    app.executeActiveTabJs("window.wheels = 0; scrollTo(0,600)");
    tick(45);
    replay("0.66 0.25 0.025", true);
    tick(45);
    app.executeActiveTabJs("window.beforePan = visualViewport.pageTop;"
                           "document.title = visualViewport.scale > 1.4 ? 'zoomed' : 'no zoom'");
    if (!waitFor("zoomed")) return fail("Pinch did not zoom the page");

#ifdef _WIN32
    // Windows sends precise scroll phases while the visual viewport is zoomed.
    replay("-24 10 -18 .78");
    tick(40);
    app.executeActiveTabJs("document.title = visualViewport.pageTop > window.beforePan + 20 && "
                           "window.wheels > 0 ? 'panned' : 'no pan'");
    if (!waitFor("panned")) return fail("Zoomed page did not pan");
#else
    app.onInput(wheel);
    // Start the next pinch while Chromium's implicit wheel end is pending.
    auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < 240ms) tick(1);
    // A small pan at this zoom stays inside the visual viewport. The layout
    // viewport (scrollY) need not move, and zooming out consumes the offset.
    app.executeActiveTabJs("document.title = window.wheels === 1 && "
                           "Math.abs(window.stepY * visualViewport.scale - " + std::to_string(distance) + ") < 1 && "
                           "Math.abs(visualViewport.pageTop - window.beforePan - window.stepY) < 1.5 "
                           "? 'panned' : 'wrong zoomed step'");
    if (!waitFor("panned")) return fail("Zoomed wheel did not pan once by its reported delta");
#endif
    auto pinch = replay("-0.85 0.35 0.03", true);
    tick(110);
#ifdef _WIN32
    app.executeActiveTabJs("document.title = window.wheels > 0 && "
#else
    app.executeActiveTabJs("document.title = window.wheels === 1 && Math.abs(scrollY - 600) < 3 && "
#endif
                           "Math.abs(visualViewport.scale - 1) < 0.01 ? 'restored' : 'lost scroll or page'");
    if (!waitFor("restored")) return fail("Wheel to pinch lost the original page, scale or scroll position");
    if (pinch.w <= 0 || pinch.w >= resting.w || std::abs(pageFrame().w - resting.w) >= 1)
        return fail("Pinch overshoot failed to shrink and settle");

#ifdef __linux__
    // Also cover a wheel arriving *during* a long pinch. The wheel must
    // reach the page exactly once and the pinch must continue to zoom.
    app.executeActiveTabJs("window.beforeWheel = scrollY");
    replay("0.66 0.98 0.025", true, false, {12});
    tick(45);
    app.executeActiveTabJs("document.title = window.wheels === 2 && scrollY > window.beforeWheel && "
                           "visualViewport.scale > 1.4 ? 'overlap' : 'lost input'");
    if (!waitFor("overlap")) return fail("Wheel during pinch interrupted scroll or zoom");
    replay("-0.85 0.35 0.03", true);
    tick(110);

    // Multiple clicks while crossing 1x can leave Chromium finishing a
    // smooth scroll on the old viewport after the pinch has ended.
    app.executeActiveTabJs("scrollTo(0,0)");
    tick(45);
    replay("0.66 0.25 0.025", true);
    tick(85);
    app.executeActiveTabJs("document.title = scrollY === 0 && visualViewport.scale > 1.4 "
                           "? 'zoomed at top' : 'wrong starting position'");
    if (!waitFor("zoomed at top")) return fail("Could not start pinch at the top of the page");
    replay("-0.85 0.35 0.03", true, false, {11, 21, 34});
    tick(110);
    app.executeActiveTabJs("document.title = window.wheels === 5 && "
                           "Math.abs(visualViewport.scale - 1) < 0.01 ? 'returned' : 'lost wheel or page'");
    if (!waitFor("returned")) return fail("Wheel burst during zoom out lost the document or a click");
#endif
    app.executeActiveTabJs("scrollTo(0,0); document.title = 'first'");
    tick(75);
    const auto top = replay("12 4 0");
    tick(130);
    if (top.y <= resting.y || std::abs(pageFrame().y - resting.y) >= 1)
        return fail("Top overshoot failed to stretch and settle");
    auto key = lg::InputEvent::signal(lg::InputEvent::KeyDown);
    key.keyCode = lg::KeyCode::UpArrow;
    app.onInput(key);
    float peak = 0;
    for (int i = 0; i < 130; ++i) {
        tick(1);
        peak = std::max(peak, pageFrame().y - resting.y);
    }
    if (peak < 3 || std::abs(pageFrame().y - resting.y) >= 1)
        return fail("Arrow key failed to stretch and settle at the top edge");
    app.navigateActiveTab(second);
    if (!waitFor("second")) return fail("Second page failed to load");
    tick(55);
    replay("swipe 62 7 0", false, true);
    tick(100);
    if (current().address != second) return fail("Cancelled back changed the page");
    replay("swipe 62 12 0");
    tick(100);
    if (current().address != first || !waitFor("first")) return fail("Back failed");
    replay("swipe -62 7 0", false, true);
    tick(100);
    if (current().address != first) return fail("Cancelled forward changed the page");
    replay("swipe -62 12 0");
    tick(110);
    if (current().address != second || !waitFor("second")) return fail("Forward failed");
    replay("-38 6 -25 .72");
    tick(48);
    app.executeActiveTabJs("document.title = scrollY > 20 ? 'resumed' : 'stuck'");
    return waitFor("resumed") ? 0 : fail("Page could not scroll after history navigation");
}

#ifdef _WIN32
extern "C" __declspec(dllexport) int RunWinMain(HINSTANCE, LPWSTR, int, void* sandbox, cef_version_info_t*) {
    if (!sandbox) return 1;
    int argc = 0;
    char** argv = nullptr;
#else
int main(int argc, char** argv) {
    void* sandbox = nullptr;
#endif
    auto& engine = WebEngine::shared();
    const int child = engine.executeSubprocess(argc, argv, sandbox);
    if (child >= 0) return child;
#ifdef _WIN32
    if (FAILED(OleInitialize(nullptr))) return 1;
    struct OleLifetime { ~OleLifetime() { OleUninitialize(); } } ole;
    const auto* directory = _wgetenv(L"SAFARIUM_DESKTOP_TEST_DIR");
    if (!directory || !fs::is_directory(directory) || !fs::is_empty(directory)) return 1;
    const fs::path root(directory);
    if (_putenv_s("SAFARIUM_PROFILE_DIR", (root / "profile").string().c_str()) ||
        _putenv_s("SAFARIUM_AI_DIR", (root / "ai").string().c_str())) return 1;
#else
    auto pattern = (fs::temp_directory_path() / "safarium-gesture-XXXXXX").string();
    if (!mkdtemp(pattern.data())) return 1;
    const fs::path root(pattern);
    setenv("HOME", root.c_str(), 1);
    setenv("SAFARIUM_PROFILE_DIR", (root / "profile").c_str(), 1);
    setenv("SAFARIUM_AI_DIR", (root / "ai").c_str(), 1);
    setenv("XDG_CONFIG_HOME", (root / "config").c_str(), 1);
    setenv("XDG_CACHE_HOME", (root / "cache").c_str(), 1);
    setenv("XDG_DATA_HOME", (root / "data").c_str(), 1);
#endif
    // Each process has its own scratch space. Only the loopback test owns
    // and removes the shared data directory used for the four launches.
    const char* sharedProfile = std::getenv("SAFARIUM_TEST_PROFILE_DATA");
    if (sharedProfile) {
        const fs::path profile(sharedProfile);
        if (!profile.filename().string().starts_with("SafariumNotify-") || fs::is_symlink(profile) ||
            !fs::is_directory(profile) || !fs::equivalent(profile.parent_path(), root.parent_path())) return 1;
#ifdef _WIN32
        if (_putenv_s("SAFARIUM_PROFILE_DIR", sharedProfile)) return 1;
#else
        if (setenv("SAFARIUM_PROFILE_DIR", sharedProfile, 1)) return 1;
#endif
    }
    configureUI();
    int result = 1;
    {
        SafariumApp app;
        if (engine.initialize(argc, argv, sandbox, &app.privacyEngine(), app.settingsStore().data().downloadsLocation)) {
            result = lg::runHeadlessSession(app, 1, [&](lg::Renderer& renderer) {
                if (sharedProfile) {
                    const char* url = std::getenv("SAFARIUM_FIXTURE_URL");
                    if (!url || !app.browserProfile()->profiles.finishPendingDeletions()) return 1;
#ifdef _WIN32
                    // Clear History works independently of the native Windows
                    // Hello capability query made when drawing Privacy Settings.
                    const bool settings = std::getenv("SAFARIUM_TEST_PROFILE_SETTINGS") != nullptr;
#else
                    constexpr bool settings = true;
#endif
                    return exerciseProfileWebsiteData(app, renderer, url, settings);
                }
                if (std::getenv("SAFARIUM_TEST_FAVICONS")) {
                    const char* url = std::getenv("SAFARIUM_FIXTURE_URL");
                    return url ? exerciseFavicons(app, renderer, url) : 1;
                }
                if (std::getenv("SAFARIUM_TEST_READER_ONLY")) {
                    const char* url = std::getenv("SAFARIUM_FIXTURE_URL");
                    return url ? exerciseReader(app, renderer, url) : 1;
                }
                if (std::getenv("SAFARIUM_TEST_APP_LINKS")) {
                    const char* url = std::getenv("SAFARIUM_FIXTURE_URL");
                    return url ? exerciseAppLinks(app, renderer, url) : 1;
                }
                if (std::getenv("SAFARIUM_TEST_PIP_ONLY"))
                    return exercisePageTool(app, root / "video.html", PageTool::PictureInPicture);
                if (std::getenv("SAFARIUM_TEST_TRANSLATE_ONLY"))
                    return exercisePageTool(app, root / "translate.html", PageTool::Translate);
                return checkGestures(app, renderer, root);
            });
            app.closeWebTabs();
            engine.shutdown();
        }
    }
#ifndef _WIN32
    fs::remove_all(root);
#endif
    return result;
}
