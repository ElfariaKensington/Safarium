#include "../resources/fonts/ui_fonts.hpp"
#include "safarium_app.hpp"
#include "described_extension_installation.hpp"
#include "local_extension_install.hpp"
#include "extension_runtime_mac.hpp"
#include "cef_surface_mac.hpp"
#include "download_dock_target.hpp"
#include "json_lite.hpp"
#include "notify_live_cases.hpp"
#include "notify_editor_cases.hpp"
#include "profile_window_cases.hpp"
#include "recent_detail_cases.hpp"
#include "profile_data_cases.hpp"
#include "page_tool_cases.hpp"
#include "reader_cases.hpp"
#include "favicon_cases.hpp"
#include "native_motion_cases.hpp"
#include "inline_menu_cases.hpp"
#include "page_feedback_cases.hpp"
#include "refresh_navigation_cases.hpp"
#include "app_link_cases.hpp"
#include "trackpad_replay.hpp"
#include <CoreFoundation/CFRunLoop.h>
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <atomic>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <thread>

using namespace safarium;
using namespace lg;
namespace fs = std::filesystem;

namespace safarium {
bool macWatchingNativePaintsForTesting(const WebTab& tab);
}

// Use a windowless tab to inspect Chromium's actual drag bitmap before the OS
// takes over. The blue center fills a square cover crop. Stretching shows red.
static int exerciseImageDrag(const fs::path& dir) {
    const auto path = dir / "drag-image.html";
    std::ofstream(path) << R"HTML(<!doctype html><body style="margin:30px">
        <img style="width:120px;height:120px;background:lime">
        <div style="width:50px;height:30px;background:orange"></div>
        <p id="words" style="position:absolute;left:30px;top:80px;margin:0;font:24px/40px sans-serif" hidden>Selected words</p>
        <textarea style="position:absolute;left:30px;top:240px;width:350px;height:70px"
                  oninput="document.title=this.value"></textarea>
        <script>
        const c = document.createElement('canvas'), ctx = c.getContext('2d');
        c.width = 400; c.height = 200;
        ctx.fillStyle = 'red'; ctx.fillRect(0, 0, 400, 200);
        ctx.fillStyle = 'blue'; ctx.fillRect(100, 0, 200, 200);
        const img = document.images[0];
        img.style.objectFit = location.hash === '#contain' ? 'contain' : 'cover';
        if (location.hash === '#custom')
            img.ondragstart = e => e.dataTransfer.setDragImage(document.querySelector('div'), 8, 6);
        img.onload = () => {
            if (location.hash === '#text') {
                const words = document.querySelector('#words');
                words.hidden = false;
                words.onmousemove = () => {
                    if (document.title !== 'hover') getSelection().selectAllChildren(words);
                    document.title = 'hover';
                };
            }
            document.title = 'ready';
        };
        img.onmousemove = () => document.title = 'hover';
        img.src = c.toDataURL();
        </script>)HTML";
    auto& engine = WebEngine::shared();
    auto until = [&](auto predicate) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!predicate() && std::chrono::steady_clock::now() < deadline) {
            engine.pumpMessageLoop();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return predicate();
    };
    for (std::string mode : {"cover", "contain", "custom", "text"}) {
        std::string title;
        bool started = false, correct = false;
        DragData fragment;
        WebTabCallbacks callbacks;
        callbacks.onTitleChange = [&](const std::string& value) { title = value; };
        callbacks.onStartDragging = [&](const DragData& data, uint32_t, const Image& image, Vec2 hotspot, int, int) {
            started = true;
            if (mode == "text") {
                fragment = data;
                correct = data.isFragment && data.text == "Selected words";
                return false;
            }
            if (!image) return false;
            if (mode == "custom") {
                correct = image.width() == 100 && image.height() == 60 && hotspot.x == 8 && hotspot.y == 6;
            } else if (image.width() == 240 && image.height() == 240 && hotspot.x == 40 && hotspot.y == 70) {
                // At 2x, (20,20) is blue for cover and in the green margin for contain.
                const auto* pixel = image.pixels().data() + (20 * image.width() + 20) * 4;
                correct = pixel[mode == "cover" ? 2 : 1] > 200 && pixel[0] < 30;
            }
            if (!correct) std::cerr << "Unexpected preview " << image.width() << "x" << image.height()
                                    << " at " << hotspot.x << "," << hotspot.y << '\n';
            return false;
        };
        auto tab = engine.createTab("file://" + path.string() + "#" + mode, 640, 480, 2, std::move(callbacks));
        if (!tab) return 1;
        if (until([&] { return title == "ready"; })) {
            tab->setFocus(true);
            // Wait for hit testing to reach the image, even on a cold renderer.
            int step = 0;
            until([&] {
                if (title == "hover") return true;
                if (step++ % 8 == 0) tab->sendMouseMove(70 + (step / 8) % 2, 100, false);
                return false;
            });
            tab->sendMouseClick(70, 100, 0, false, 1);
            if (mode == "text") {
                const auto held = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
                until([&] { return std::chrono::steady_clock::now() >= held; });
            }
            tab->sendMouseMove(95, 110, false, 16u);
            until([&] { return started; });
            tab->sendMouseClick(95, 110, 0, true, 1);
            if (mode == "text" && correct) {
                tab->dragTargetEnter(fragment, 100, 265, DragOperation::Copy, 0);
                tab->dragTargetOver(100, 265, DragOperation::Copy, 0);
                correct = until([&] { return tab->currentDragOperation() != DragOperation::None; });
                if (correct) {
                    tab->dragTargetDrop(100, 265, 0);
                    correct = until([&] { return title == fragment.text; });
                }
            }
        }
        tab->close();
        if (!correct) {
            std::cerr << "Content drag failed for " << mode << " (title=" << title << ", started=" << started << ")\n";
            return 1;
        }
    }
    return 0;
}

static bool exerciseBackgroundInsertion(bool reduceMotion) {
    SafariumApp app(true);
    app.setReducedMotion(reduceMotion);
    app.settingsStore().data().tabLayout = "compact";
    app.setViewport(1200, 800);
    auto& bar = app.toolbar();
    app.navigateActiveTab("safarium://history");
    bar.layout(1200, 800);
    const auto original = bar.tabRect(0);
    app.openBackgroundTab("safarium://start");
    if (bar.tabs.size() != 2 || bar.selected != 0) return false;
    const auto start = bar.captureVisualTabRects();
    const float target = bar.tabRect(1).w;
    if (reduceMotion) return start[1].w == target && start[0].x == bar.tabRect(0).x;
    if (start[1].w >= target || std::abs(start[0].x - original.x) > .1f) return false;
    bar.tick(.045f);
    const auto mid = bar.captureVisualTabRects();
    if (mid[1].w <= start[1].w || mid[1].w >= target) return false;
    app.openBackgroundTab("safarium://start");
    if (bar.tabs.size() != 3 || bar.selected != 0) return false;
    const auto resumed = bar.captureVisualTabRects();
    if (std::abs(resumed[1].x - mid[1].x) > .1f || std::abs(resumed[1].w - mid[1].w) > .1f ||
        resumed[2].w >= bar.tabRect(2).w)
        return false;
    bar.tick(.4f);
    const auto end = bar.captureVisualTabRects();
    for (int i = 0; i < 3; ++i)
        if (end[i].x != bar.tabRect(i).x || end[i].w != bar.tabRect(i).w) return false;
    return bar.selected == 0 && bar.tabs[0].address == "safarium://history";
}

// Check key and pointer dispatch before starting Chromium so these synthetic URLs
// never result in network requests.
static bool exerciseAddressBar() {
    SafariumApp app(true);
    auto& bar = app.toolbar();
#ifdef __APPLE__
    // The window must own its buttons before the first focus event.
    if (!app.windowConfig().macOSNativeWindowButtons || bar.lights.visible ||
        app.windowConfig().trafficLights.visible) return false;
    app.setWebFullscreen(true);
    if (app.windowConfig().macOSNativeWindowButtons) return false;
    app.setWebFullscreen(false);
    if (!app.windowConfig().macOSNativeWindowButtons || bar.lights.visible) return false;
    // Hover must never swap the painter or remove the system hit targets.
    app.onInput(InputEvent::signal(InputEvent::FocusLost));
    for (float x : {26.f, 36.f, 49.f, 63.f, 72.f, 90.f, 150.f}) {
        auto move = InputEvent::signal(InputEvent::MouseMove);
        move.x = x;
        move.y = 26;
        app.onInput(move);
        if (!app.windowConfig().macOSNativeWindowButtons || !bar.lights.visible) return false;
    }
    app.onInput(InputEvent::signal(InputEvent::PointerLeave));
    if (!app.windowConfig().macOSNativeWindowButtons || !bar.lights.visible) return false;
    app.setWebFullscreen(true);
    if (app.windowConfig().macOSNativeWindowButtons || bar.lights.visible) return false;
    app.setWebFullscreen(false);
    if (!app.windowConfig().macOSNativeWindowButtons || !bar.lights.visible) return false;
    app.onInput(InputEvent::signal(InputEvent::FocusGained));
    if (!app.windowConfig().macOSNativeWindowButtons || bar.lights.visible) return false;
#endif
    auto type = [&](std::string text) {
        bar.focusAddress();
        auto event = InputEvent::signal(InputEvent::KeyDown);
        event.text = std::move(text);
        app.onInput(event);
    };
    auto key = [&](uint32_t code) {
        auto event = InputEvent::signal(InputEvent::KeyDown);
        event.keyCode = code;
        app.onInput(event);
    };
    auto& settings = app.settingsStore().data();
    settings.samePrivateSearch = false;
    settings.privateSearchEngine = SearchEngineId::Kagi;
    app.navigateActiveTab("https://journal.example.org/");
    bar.newTab();
    type("journal");
    if (bar.addressPanelHeight >= 460 || bar.tabs[1].address != "") return false;
    key(KeyCode::DownArrow);
    key(KeyCode::Return);
    if (bar.editing() || bar.selected != 0 || bar.tabs.size() != 2) return false;
    app.selectTab(1);
    type("journal");
    const auto panel = bar.addressPanel();
    auto click = InputEvent::signal(InputEvent::MouseDown);
    click.x = panel.center().x;
    click.y = panel.y + 8 + 44 + 28 + 20; // Center of the first Switch to Tab row.
    app.onInput(click);
    click.type = InputEvent::MouseUp;
    app.onInput(click);
    if (bar.editing() || bar.selected != 0 || bar.tabs.size() != 2) return false;
    app.selectTab(1);
    type("journal");
    key(KeyCode::UpArrow);
    key(KeyCode::Return);
    if (bar.tabs[1].address != "https://kagi.com/search?q=journal") return false;
    type("localhost:8080/api");
    key(KeyCode::Return);
    if (bar.tabs[1].address != "http://localhost:8080/api") return false;
    auto bookmark = InputEvent::signal(InputEvent::KeyDown);
#ifdef __APPLE__
    bookmark.cmd = true;
#else
    bookmark.ctrl = true;
#endif
    bookmark.ch = 'd';
    auto originalCount = app.bookmarksStore().all().size();
    app.onInput(bookmark);
    app.onInput(bookmark);
    bookmark.shift = true;
    app.onInput(bookmark);
    const auto& url = bar.tabs[1].address;
    if (app.bookmarksStore().all().size() != originalCount + 2 ||
        !app.bookmarksStore().isBookmarked(url) || !app.bookmarksStore().isInReadingList(url) ||
        !BookmarksStore().isBookmarked(url)) return false;
    type("cancel the edit");
    key(KeyCode::Escape);
    if (bar.editing() || bar.tabs[1].address != "http://localhost:8080/api") return false;

    // Regression: mid-URL editing & TopHit Backspace suppression through SafariumApp::onInput.
    app.historyStore().recordVisit("https://code.example.org/org/project", "Org Project");
    app.historyStore().recordVisit("https://code.example.org/org-v2/project-extra", "Org Project V2");
    app.bookmarksStore().addBookmark("Docs Guide", "https://docs.example.org/guide/getting-started", "Favorites");

    auto typeRaw = [&](const char* ch) {
        auto ev = InputEvent::signal(InputEvent::KeyDown);
        ev.text = ch;
        app.onInput(ev);
    };

    // Switch, bookmark and history matches can appear first without being
    // completions. Only an explicit selection should replace the typed query.
    for (bool goldenGate : {false, true}) {
        settings.goldenGateSuggestionLayout = goldenGate;
        for (bool suggestions : {true, false}) {
            settings.includeSearchSuggestions = suggestions;
            type("ournal");
            key(KeyCode::Return);
            if (bar.selected != 1 || bar.tabs[1].address != "https://kagi.com/search?q=ournal") return false;
            type("ournal");
            key(KeyCode::DownArrow);
            key(KeyCode::Return);
            if (bar.selected != 0 || bar.editing()) return false;
            app.selectTab(1);
            type("getting-started");
            key(KeyCode::KeypadEnter);
            if (bar.tabs[1].address != "https://kagi.com/search?q=getting-started") return false;
        }
        settings.includeSearchSuggestions = true;
        type("ournal");
        auto press = InputEvent::signal(InputEvent::MouseDown);
        press.x = bar.addressPanel().center().x;
        press.y = bar.addressPanel().y + 37; // First row before and after rebuilding suggestions.
        app.onInput(press);
        typeRaw("new");
        press.type = InputEvent::MouseUp;
        app.onInput(press);
        if (!bar.editing() || bar.addressEditorText() != "ournalnew") return false;
        key(KeyCode::Escape);
    }
    settings.goldenGateSuggestionLayout = false;
    // A background navigation can reuse a slot while its old Switch to Tab row is visible.
    type("journal");
    key(KeyCode::DownArrow);
    bar.tabs[0].address = "https://unrelated.example/";
    key(KeyCode::Return);
    if (bar.selected != 1 || bar.tabs[1].address != "https://journal.example.org/" ||
        bar.tabs[0].address != "https://unrelated.example/") return false;

    // (a) TopHit suffix auto-fills when typing prefix at end, and single Backspace deletes suffix without re-appending it.
    bar.focusAddress();
    typeRaw("docs");
    if (bar.addressEditorText() != "docs.example.org/guide/getting-started") return false;
    key(KeyCode::Backspace);
    if (bar.addressEditorText() != "docs" || bar.addressCaretByte() != 4) return false;
    key(KeyCode::Return);
    if (bar.editing() || bar.tabs[1].address != "https://kagi.com/search?q=docs") return false;

    // (b) Mid-URL editing (typing + Backspace + Return) never jumps caret to the end.
    app.navigateActiveTab("https://code.example.org/org/project");
    bar.focusAddress();
    key(KeyCode::RightArrow); // collapse initial selectAll to end (byte 36)
    for (int i = 0; i < 8; ++i) key(KeyCode::LeftArrow); // before "/project" (byte 28)
    if (bar.addressCaretByte() != 28) return false;
    typeRaw("-");
    if (bar.addressCaretByte() != 29 || bar.addressEditorText() != "https://code.example.org/org-/project") return false;
    typeRaw("v");
    if (bar.addressCaretByte() != 30 || bar.addressEditorText() != "https://code.example.org/org-v/project") return false;
    typeRaw("2");
    if (bar.addressCaretByte() != 31 || bar.addressEditorText() != "https://code.example.org/org-v2/project") return false;
    key(KeyCode::Backspace);
    key(KeyCode::Backspace);
    key(KeyCode::Backspace);
    if (bar.addressCaretByte() != 28 || bar.addressEditorText() != "https://code.example.org/org/project") return false;
    typeRaw("2");
    if (bar.addressCaretByte() != 29 || bar.addressEditorText() != "https://code.example.org/org2/project") return false;
    key(KeyCode::Return);
    return !bar.editing() && bar.tabs[1].address == "https://code.example.org/org2/project";
}

static int exerciseNestedScrolling(SafariumApp& app, const fs::path& page, Renderer& renderer) {
    std::ofstream(page) << R"HTML(
        <!doctype html><title>Loading scroller</title>
        <style>
            body { margin: 0; height: 3000px; }
            section { position: fixed; top: 120px; left: 50px; width: 250px; height: 200px; overflow: auto; background: red; }
            article { height: 500px; background: blue; }
        </style>
        <section id="box"><article></article></section>
        <script>
            scrollTo(0, 600);
            box.scrollTop = 150;
            setInterval(() => document.title = [scrollY, box.scrollTop, getComputedStyle(box).overscrollBehaviorY].join(), 20);
        </script>
    )HTML";
    app.setViewport(1200, 800);
    app.navigateActiveTab("file://" + page.string());
    auto title = [&]() -> const std::string& { return app.toolbar().tabs[app.toolbar().selected].title; };
    auto pump = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            app.tick(1.f / 120);
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.003, false);
            std::this_thread::sleep_for(std::chrono::milliseconds(6));
        }
    };
    auto wheel = [&](ScrollPhase phase, float delta) {
        auto event = InputEvent::signal(InputEvent::Scroll);
        event.precise = true;
        event.phase = phase;
        event.x = 100;
        event.y = 260;
        event.dy = delta;
        app.onInput(event);
        pump(8);
    };
    for (int i = 0; i < 50 && title() != "600,150,auto"; ++i) pump(10);
    if (title() != "600,150,auto") {
        std::cerr << "Nested scroller setup: " << title() << '\n';
        return 1;
    }
    auto scrollThroughEdge = [&](float delta, const char* edge) {
        wheel(ScrollPhase::MayBegin, 0);
        wheel(ScrollPhase::Began, delta);
        for (int i = 0; i < 12; ++i) wheel(ScrollPhase::Changed, delta);
        const auto observed = title();
        wheel(ScrollPhase::Ended, 0);
        std::cout << "Nested scroll: " << observed << '\n';
        return observed.find(edge) != std::string::npos && !observed.starts_with("600,");
    };
    if (!scrollThroughEdge(-24, ",300,auto")) return 1;
    app.executeActiveTabJs("scrollTo(0, 600); box.scrollTop = 150;");
    pump(40);
    if (title() != "600,150,auto" || !scrollThroughEdge(24, ",0,auto")) return 1;
    // A pinned inner scroller with no ancestor to chain to should stretch its
    // content while leaving the document and its layout scroll offsets in place.
    app.executeActiveTabJs("document.body.style.height = '100vh'; scrollTo(0,0); box.scrollTop = 0;");
    auto sample = [&]() -> std::array<uint8_t, 3> {
        DrawList frame;
        app.buildDrawList(frame, renderer);
        for (const auto& image : frame.images) {
            if (image.frame.w < 1100 || image.frame.h < 600 || image.image.width() < 1100) continue;
            const auto pixels = image.image.pixels();
            const auto x = size_t(100 * image.image.width() / image.frame.w);
            const auto y = size_t(130 * image.image.height() / image.frame.h);
            const auto offset = (y * image.image.width() + x) * 4;
            if (pixels.size() >= offset + 4) return {pixels[offset], pixels[offset + 1], pixels[offset + 2]};
        }
        return {};
    };
    pump(40);
    wheel(ScrollPhase::MayBegin, 0);
    const auto beforeBounce = sample();
    wheel(ScrollPhase::Began, 24);
    for (int i = 0; i < 5; ++i) wheel(ScrollPhase::Changed, 24);
    const auto stretched = sample();
    const auto pinned = title();
    wheel(ScrollPhase::Ended, 0);
    pump(120);
    const auto settled = sample();
    if (beforeBounce[2] < 200 || stretched == beforeBounce || settled != beforeBounce ||
        pinned != "0,0,contain") {
        std::cerr << "Nested elastic frame " << pinned
                  << ": " << int(beforeBounce[0]) << ',' << int(beforeBounce[2])
                  << " -> " << int(stretched[0]) << ',' << int(stretched[2])
                  << " -> " << int(settled[0]) << ',' << int(settled[2]) << '\n';
        return 1;
    }

    // A stationary pointer can be over a new scroll container after a page
    // changes layout. The root remains at zero in both of these layouts.
    std::ofstream(page) << R"HTML(
        <!doctype html><title>Loading columns</title>
        <style>html,body { height:100%; margin:0; overflow:hidden }
               main { height:3500px }</style>
        <div id="host"><main></main></div>
        <script>
            let column = document.body;
            function useBody() {
                column.style.overflowY = 'auto';
                column.scrollTop = 600;
            }
            function useSlot() {
                column.scrollTop = 0;
                column.style.overflow = 'visible';
                column.style.height = '200vh';
                document.documentElement.style.overflowY = 'auto';
                const shadow = host.attachShadow({mode:'open'});
                shadow.innerHTML = '<div style="height:100vh;width:45vw;overflow:auto"><slot></slot></div>';
                column = shadow.firstChild;
                column.scrollTop = 600;
            }
            setInterval(() => document.title = 'column:' + column.scrollTop, 20);
        </script>
    )HTML";
    app.navigateActiveTab("file://" + page.string() + "?columns");
    for (int i = 0; i < 50 && title() != "column:0"; ++i) pump(8);
    if (title() != "column:0") return 1;
    auto checkColumn = [&](const char* setup) {
        wheel(ScrollPhase::MayBegin, 0);
        wheel(ScrollPhase::Cancelled, 0);
        app.executeActiveTabJs(setup);
        for (int i = 0; i < 30 && title() != "column:600"; ++i) pump(4);
        wheel(ScrollPhase::MayBegin, 0);
        const auto& viewport = app.activeWebSlotForTesting().viewport;
        const bool early = viewport.innerUp;
        wheel(ScrollPhase::Began, 20);
        const bool canMove = viewport.innerUp;
        for (int i = 0; i < 4; ++i) wheel(ScrollPhase::Changed, 20);
        wheel(ScrollPhase::Ended, 0);
        pump(32);
        const auto observed = title();
        std::cout << setup << " innerUp=" << early << "->" << canMove << " after drag " << observed << '\n';
        return canMove && observed.starts_with("column:") &&
            std::atoi(observed.c_str() + 7) < 600 && std::atoi(observed.c_str() + 7) > 0;
    };
    bool bodyScrolled = checkColumn("useBody()");
    bool slotScrolled = checkColumn("useSlot()");
    if (!bodyScrolled || !slotScrolled) return 1;
    app.executeActiveTabJs("column.scrollTop = 0");
    pump(20);
    if (title() != "column:0" || app.activeWebSlotForTesting().viewport.innerUp) {
        std::cerr << "Shadow scroller failed to release at the top " << title() << '\n';
        return 1;
    }
    return 0;
}

static int exerciseExtensions(SafariumApp& app, const fs::path& page, Renderer& renderer) {
    auto fail = [](const char* message) { std::cerr << message << '\n'; return 1; };
    auto until = [&](auto predicate) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            app.tick(1.f / 60);
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.003, false);
            if (predicate()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };
    if (const char* archive = std::getenv("SAFARIUM_TEST_EXTENSION_ARCHIVE")) {
        auto registry = std::make_shared<ExtensionRegistryStore>();
        LocalExtensionInstall job(archive, registry, [] {});
        if (!until([&] { job.advance(); return job.finished(); }) || !job.error().empty()) {
            std::cerr << job.error() << '\n';
            return fail("Extension archive did not install");
        }
        if (registry->extensions().size() != 1 ||
            !fs::is_regular_file(fs::path(registry->extensions().front().path) / "manifest.json"))
            return fail("Extension archive did not reach the persistent registry");
        std::cout << "Installed " << registry->extensions().front().name << ' '
                  << registry->extensions().front().version << '\n';
        return 0;
    }
    {
        SafariumApp privateStart(true);
        privateStart.setViewport(1200, 800);
        auto key = InputEvent::signal(InputEvent::KeyDown);
        key.ch = 'd';
        privateStart.onInput(key);
        for (int i=0; i<24; ++i) privateStart.tick(1.f/60);
        DrawList frame;
        privateStart.buildDrawList(frame, renderer);
        if (frame.backdrop.darkMode || !privateStart.isPrivateMode())
            return fail("A plain letter changed the private start page theme");
        privateStart.closeWebTabs();
    }
    // Exercise the real browser extension manager on an inert unpacked package.
    const auto package = page.parent_path() / "extension-fixture";
    fs::create_directory(package);
    const bool detailsTest = std::getenv("SAFARIUM_TEST_EXTENSION_DETAILS") != nullptr;
    std::ofstream(package / "manifest.json") << (detailsTest
        ? R"({"manifest_version":3,"name":"Details fixture","version":"1.0","host_permissions":["<all_urls>"],
              "commands":{"test-key":{"description":"Test shortcut"}},"action":{"default_popup":"popup.html"}})"
        : R"({"manifest_version":3,"name":"Local extension fixture","version":"1.0","permissions":["activeTab"],"action":{"default_popup":"popup.html"}})");
    auto& engine = WebEngine::shared();
    std::ofstream(package / "popup.html") << R"(<script src="popup.js"></script>)";
    std::ofstream(package / "popup.js") << R"JS(
        chrome.tabs.query({active:true,currentWindow:true}).then(([t]) => {
            document.title = [t.id,t.url,t.title,t.incognito].join('|');
        });
    )JS";
    struct ExtensionResult { bool completed = false, success = false; std::string detail; };
    auto installed = std::make_shared<ExtensionResult>();
    engine.loadUnpackedExtension(package.string(), [installed](bool ok, std::string result) {
        installed->completed = true; installed->success = ok; installed->detail = std::move(result);
    });
    if (!until([&] { return installed->completed; }) || !installed->success) {
        std::cerr << "Extension install status: " << (installed->completed ? installed->detail : "No completion") << '\n';
        return fail("Live extension manager did not install a local package");
    }
    const auto extensionID = installed->detail;
    if (detailsTest) {
        auto verify = [&](const std::string& expectedAccess, bool bound) {
            auto reply = std::make_shared<ExtensionResult>();
            engine.extensionDetails(extensionID, {}, {}, [reply](bool ok, std::string result) {
                *reply = {true, ok, std::move(result)};
            });
            Json data;
            if (until([&] { return reply->completed; }) && reply->success && Json::parse(reply->detail, data) &&
                data.get("access").asString() == expectedAccess) {
                for (const auto& pair : data.get("bindings").aval)
                    if (pair.aval.size() == 2 && pair.aval[0].asString() == "test-key" &&
                        !pair.aval[1].asString().empty() == bound) return true;
            }
            std::cerr << "Extension details did not round-trip: " << reply->detail << '\n';
            return false;
        };
        if (!verify("ON_ALL_SITES", false) ||
            !app.extensionStore().registerInstalled(extensionID, package.string())) return 1;
        std::shared_ptr<SafariumApp> prefs;
        app.onOpenWindow = [&](std::shared_ptr<PlatformApp> child, WindowKind) {
            prefs = std::static_pointer_cast<SafariumApp>(child);
            prefs->recordedWindow.emplace();
            return true;
        };
        app.setSettingsTab(4);
        app.setSettingsSheetOpen(true);
        app.onOpenWindow = {};
        if (!prefs) return fail("Could not open extension settings");
        prefs->setViewport(880, 616);
        prefs->setReducedMotion(true);
        prefs->onInput(InputEvent::signal(InputEvent::FocusGained));
        auto label = [&](const std::string& value) {
            prefs->tick(1.f / 60);
            DrawList frame;
            prefs->buildDrawList(frame, renderer);
            for (const auto& t : frame.texts) if (t.text == value) return Vec2{t.x, t.y};
            return Vec2{-1, -1};
        };
        auto click = [&](Vec2 point) {
            for (auto type : {InputEvent::MouseMove, InputEvent::MouseDown, InputEvent::MouseUp}) {
                auto ev = InputEvent::signal(type);
                ev.x = point.x; ev.y = point.y;
                prefs->onInput(ev);
            }
        };
        if (!until([&] { return label("Edit Websites…").y > 0; })) return fail("Website editor missing");
        // An admin read queued after the pane's initial query waits for that query to complete.
        if (!verify("ON_ALL_SITES", false)) return 1;
        auto wheel = InputEvent::signal(InputEvent::Scroll);
        wheel.x = 490; wheel.y = 415; wheel.dy = -600;
        prefs->onInput(wheel);
        click(label("Edit Websites…"));
        if (prefs->settingsTab() != 3 || label("Currently Open Websites").x < 0 ||
            label("When Clicked").x >= 0 || label("For other websites:").x < 0)
            return fail("Edit Websites did not open extension website settings");
        if (!verify("ON_ALL_SITES", false)) return 1;
        auto capture = [&](const char* variable, const DrawList& frame) {
            const char* path = std::getenv(variable);
            if (!path || !*path) return true;
            renderer.resize(int(frame.backdrop.viewportW * 2), int(frame.backdrop.viewportH * 2), 2);
            return renderer.captureNextFrameToPNG(path) && renderer.renderImmediate(frame, true);
        };
        app.browserProfile()->settingsOpenHosts = {"example.test", "another.test"};
        prefs->setViewport(880, 552);
        DrawList websites;
        prefs->buildDrawList(websites, renderer);
        if (!capture("SAFARIUM_WEBSITES_CAPTURE", websites)) return fail("Could not capture Websites");
        auto selectAccess = [&](Vec2 point, const std::string& choice) {
            click(point);
            DrawList frame;
            prefs->buildDrawList(frame, renderer);
            for (const auto& t : frame.texts) {
                if (t.text == choice && std::abs(t.y - point.y) < 40 && std::abs(t.y - point.y) > 8) {
                    click({t.x+2, t.y});
                    return true;
                }
            }
            return false;
        };
        auto changeDefault = [&](const std::string& choice) {
            return selectAccess({810, label("For other websites:").y}, choice);
        };
        if (!changeDefault("Ask") || !verify("ON_CLICK", false)) return fail("Could not change default to Ask");
        if (label("example.test").x < 0 ||
            !selectAccess({790, label("example.test").y}, "Allow") || !verify("ON_SPECIFIC_SITES", false))
            return fail("Could not grant access to a single website");
        app.browserProfile()->settingsOpenHosts = {"another.test"};
        if (label("Configured Websites").x < 0 || label("example.test").y <= label("Configured Websites").y)
            return fail("A website grant disappeared when the tab closed");
        click(label("example.test"));
        click(label("Remove"));
        if (!verify("ON_CLICK", false)) return fail("Could not revoke the single website grant");
        prefs->setViewport(880, 616);
        prefs->setSettingsTab(4);
        label("Edit Websites…");
        if (!verify("ON_CLICK", false)) return 1;
        prefs->onInput(wheel);
        auto record = [&] {
            const auto clear = label("sf:xmark.circle.fill");
            click({clear.x - 38, clear.y});
            if (label("Type…").x < 0) return false;
            auto key = InputEvent::signal(InputEvent::KeyDown);
            key.cmd = key.shift = true;
            key.ch = 'y';
            prefs->onInput(key);
            return verify("ON_CLICK", true);
        };
        prefs->setReducedMotion(false);
        auto clear = label("sf:xmark.circle.fill");
        click({clear.x - 38, clear.y});
        auto promptOpacity = [&](float dt, const char* captureVariable) {
            prefs->tick(dt);
            DrawList frame;
            prefs->buildDrawList(frame, renderer);
            if (captureVariable && !capture(captureVariable, frame)) return -1.f;
            for (const auto& t : frame.texts) if (t.text == "Type…") {
                if (t.clipRect.z < 40 || t.clipRect.w > 22 || t.clipRect.w < 16) return -1.f;
                return t.color.w;
            }
            return 0.f;
        };
        const float entering = promptOpacity(.06f, "SAFARIUM_SHORTCUT_ENTER_CAPTURE");
        const float focused = promptOpacity(.12f, "SAFARIUM_SHORTCUT_FOCUS_CAPTURE");
        auto escape = InputEvent::signal(InputEvent::KeyDown);
        escape.keyCode = KeyCode::Escape;
        prefs->onInput(escape);
        const float leaving = promptOpacity(.02f, nullptr);
        if (!(0 < entering && entering < focused && 0 < leaving && leaving < focused && promptOpacity(.16f, nullptr) == 0))
            return fail("Shortcut field did not transition cleanly on focus and escape");
        prefs->setReducedMotion(true);
        if (!record()) return fail("Could not assign a shortcut in the details pane");
        click(label("sf:xmark.circle.fill"));
        if (!verify("ON_CLICK", false)) return fail("Could not clear the shortcut");
        if (!record()) return fail("Could not reassign the shortcut");
        click(label("Restore Default Shortcuts"));
        if (!verify("ON_CLICK", false)) return fail("Could not restore shortcut defaults");
        click(label("Edit Websites…"));
        label("For other websites:");
        if (!verify("ON_CLICK", false) || !changeDefault("Allow")) return fail("Could not restore default access");
        return verify("ON_ALL_SITES", false) ? 0 : 1;
    }
    {
        WebTabCallbacks callbacks;
        auto title = std::make_shared<std::string>();
        callbacks.onTitleChange = [title](const auto& value) { *title = value; };
        auto context = std::make_shared<ExtensionPopupContext>();
        context->id = extensionID;
        context->url = "https://example.test/article";
        context->title = "Selected page";
        context->tabID = 42;
        callbacks.extensionPopup = context;
        auto popup = engine.createTab("chrome-extension://" + extensionID + "/popup.html",
                                     344, 396, 2, std::move(callbacks));
        if (!popup || !until([&] { return *title == "42|https://example.test/article|Selected page|false"; }))
            return fail("Extension popup did not resolve the selected page");
        popup->close();
    }
    auto change = [&](const char* name, auto operation) {
        auto result = std::make_shared<ExtensionResult>();
        operation([result](bool ok, std::string detail) { result->completed = true; result->success = ok; result->detail = std::move(detail); });
        const bool success = until([&] { return result->completed; }) && result->success;
        if (!success) std::cerr << "Extension " << name << ": " << (result->completed ? result->detail : "No completion") << '\n';
        return success;
    };
    if (!change("disable", [&](auto done) { engine.setExtensionEnabled(extensionID, false, done); }) ||
        !change("enable", [&](auto done) { engine.setExtensionEnabled(extensionID, true, done); }) ||
        !change("allow private access", [&](auto done) { engine.setExtensionPrivateAccess(extensionID, true, done); }) ||
        !change("revoke private access", [&](auto done) { engine.setExtensionPrivateAccess(extensionID, false, done); }))
        return fail("Live extension manager did not complete enable/disable or private-access configuration");
    auto removal = std::make_shared<ExtensionResult>();
    engine.uninstallExtension(extensionID, [removal](bool ok, std::string detail) {
        removal->completed = true; removal->success = ok; removal->detail = std::move(detail);
    });
    if (!until([&] { return removal->completed; })) return fail("Extension removal did not return a result");
    if (!removal->success) {
        if (removal->detail.find("user gesture") == std::string::npos) return fail("Extension removal returned an unexpected failure");
        if (!change("disable after rejected uninstall", [&](auto done) { engine.setExtensionEnabled(extensionID, false, done); }))
            return fail("Extension manager could not disable fixture after rejected removal");
    }
    auto registry = std::make_shared<ExtensionRegistryStore>();
    DescribedExtension description{"Local reviewed fixture", "An inert stylesheet", {"example.test"}, {
        {"manifest.json", R"({"manifest_version":3,"name":"Fixture","version":"1.0","action":{"default_popup":"popup.html"},"content_scripts":[{"matches":["https://example.test/*"],"css":["style.css"]}]})"},
        {"popup.html", "<!doctype html><title>Fixture</title>"},
        {"style.css", "body { color: inherit; }"}
    }};
    DescribedExtensionDraft draft(description);
    draft.allowedSites = {"example.test"};
    auto described = std::make_shared<ExtensionResult>();
    auto complete = [described](bool ok, std::string detail) {
        described->completed = true; described->success = ok; described->detail = std::move(detail);
    };
    DescribedExtensionInstallation::install(draft, std::nullopt, registry, complete);
    if (!until([&] { return described->completed; }) || !described->success) {
        std::cerr << "Described-extension install: " << (described->completed ? described->detail : "No completion") << '\n';
        return fail("Reviewed described-extension fixture did not install");
    }
    const auto describedID = described->detail;
    auto stored = registry->extensions();
    auto entry = std::find_if(stored.begin(), stored.end(), [&](const auto& item) { return item.id == describedID; });
    if (entry == stored.end() || DescribedExtensionInstallation::read(entry->path) != draft)
        return fail("Installed described-extension metadata did not round-trip");
    auto privateSetting = [&](bool allowed) {
        ExtensionRegistryStore reopened;
        const auto& entries = reopened.extensions();
        return std::any_of(entries.begin(), entries.end(), [&](const auto& item) {
            return item.id == describedID && item.supportsPrivate && item.allowInPrivate == allowed;
        });
    };
    if (!privateSetting(false) || !registry->setAllowInPrivate(describedID, true) || !privateSetting(true) ||
        !registry->setAllowInPrivate(describedID, false) || !privateSetting(false))
        return fail("Described extension did not preserve explicit private access opt-in and revocation");
    auto packagePath = entry->path;
    auto rejectedWrite = [&](const DescribedExtensionDraft& proposal, std::optional<std::string> replace,
                             const DescribedExtensionDraft& expected) {
        *described = {};
        DescribedExtensionInstallation::install(proposal, replace, registry, complete);
        return until([&] { return described->completed; }) && !described->success &&
               DescribedExtensionInstallation::read(packagePath) == expected;
    };
    if (!rejectedWrite(draft, std::nullopt, draft) ||
        !rejectedWrite(DescribedExtensionDraft(description), describedID, draft))
        return fail("Duplicate install or wrong draft identity replaced the existing package");
    {
        SafariumApp extensionWindow(false);
        extensionWindow.setViewport(1200, 800);
        int slot = -1;
        for (int i = 0; i < int(extensionWindow.toolbar().extensions.buttons.size()); ++i) {
            const auto* ext = extensionWindow.toolbarExtensionForSlot(i);
            if (ext && ext->id == describedID) slot = i;
        }
        if (slot < 0) return fail("Extension popup fixture absent from toolbar");
        extensionWindow.setExtensionPopoverIdx(slot);
        if (extensionWindow.activeExtensionPopoverIdx() != slot) return fail("Extension popup fixture did not open");
        auto extensionContentAnimating = [&] {
            for (int i = 0; i < 90; ++i) {
                extensionWindow.tick(1.f/120);
                DrawList frame;
                extensionWindow.buildDrawList(frame,renderer);
                if (std::any_of(frame.texts.begin(), frame.texts.end(), [](const auto& text) {
                    return text.text == "Manage" || text.text == "Local reviewed fixture";
                })) return false;
                // Follow the animated bubble itself. The HTML owns the entire body.
                if (std::any_of(frame.glassOverlay.begin(), frame.glassOverlay.end(), [](const auto& glass) {
                    return glass.menuSurface && glass.shapes[0].hx > 2.f && glass.shapes[0].hx < 150.f;
                })) return true;
            }
            return false;
        };
        if (!extensionContentAnimating()) return fail("Extension popup content did not animate on opening");
        for (int i = 0; i < 90; ++i) extensionWindow.tick(1.f/60);
        const auto point = extensionWindow.toolbar().downloadButton().center();
        auto press = InputEvent::signal(InputEvent::MouseDown);
        press.x = point.x; press.y = point.y;
        extensionWindow.onInput(press);
        press.type = InputEvent::MouseUp;
        extensionWindow.onInput(press);
        if (extensionWindow.activeExtensionPopoverIdx() >= 0 || extensionWindow.toolbar().downloads.isOpen())
            return fail("Extension outside click did not dismiss and consume the popup");
        if (!extensionContentAnimating()) return fail("Extension popup content did not survive closing animation");
    }
    auto next = draft;
    next.plan.name = "Updated local fixture";
    next.allowedSites.clear();
    *described = {};
    DescribedExtensionInstallation::install(next, describedID, registry, complete);
    if (!until([&] { return described->completed; }) || !described->success || described->detail != describedID) {
        std::cerr << "Described-extension update: " << (described->completed ? described->detail : "No completion") << '\n';
        return fail("Described-extension update did not preserve its runtime identity");
    }
    ++next.revision;
    if (DescribedExtensionInstallation::read(packagePath) != next)
        return fail("Updated described-extension revision did not persist");
    if (!rejectedWrite(draft, describedID, next))
        return fail("Stale update overwrote a newer described extension");
    *described = {};
    DescribedExtensionInstallation::remove(draft, describedID, registry, complete);
    if (!described->completed || described->success)
        return fail("Stale described-extension revision was accepted");
    *described = {};
    DescribedExtensionInstallation::remove(next, describedID, registry, complete);
    if (!until([&] { return described->completed; }) || !described->success || fs::exists(packagePath) ||
        std::any_of(registry->extensions().begin(), registry->extensions().end(), [&](const auto& item) { return item.id == describedID; }))
        return fail("Described-extension removal did not clear its managed package and registry");
    // Manual installation must reach the same converter as profile imports.
    const auto legacy = page.parent_path() / "legacy-local-fixture";
    fs::create_directory(legacy);
    std::ofstream(legacy / "manifest.json") << R"({
      "manifest_version":2,"name":"Legacy local fixture","version":"1.0",
      "browser_action":{"default_title":"Legacy"},
      "background":{"scripts":["legacy.js"],"persistent":false}
    })";
    std::ofstream(legacy / "legacy.js") << "chrome.runtime.onInstalled.addListener(() => {});";
    auto legacyJob = std::make_shared<LocalExtensionInstall>(legacy,registry,[] {});
    if (!until([&] { legacyJob->advance(); return legacyJob->finished(); }) || !legacyJob->error().empty()) {
        std::cerr << legacyJob->error() << '\n';
        return fail("Manual MV2 installation failed");
    }
    auto converted = std::find_if(registry->extensions().begin(),registry->extensions().end(),
        [](const auto& ext) { return ext.name == "Legacy local fixture"; });
    Json original, staged;
    if (converted == registry->extensions().end() ||
        !Json::loadFile((legacy/"manifest.json").string(),original) || original.get("manifest_version").asInt()!=2 ||
        !Json::loadFile((fs::path(converted->path)/"manifest.json").string(),staged) ||
        staged.get("manifest_version").asInt()!=3 || !staged.has("action") ||
        staged.get("background").get("service_worker").asString().empty())
        return fail("Manual MV2 conversion did not preserve the source and stage a working MV3 manifest");
    auto localFolder = page.parent_path() / "managed-extension-fixture";
    fs::create_directory(localFolder);
    std::ofstream(localFolder / "manifest.json") << R"({
      "manifest_version":3,"name":"Managed local fixture","version":"1.0",
      "permissions":["tabs"],"host_permissions":["http://127.0.0.1/*"],
      "commands":{"autofill_login":{"description":"Fill sample","suggested_key":{"default":"Ctrl+Shift+L"}},
                  "generate_password":{"description":"Generate sample","suggested_key":{"default":"Ctrl+Shift+9"}},
                  "_execute_action":{"suggested_key":{"default":"Ctrl+Shift+Y"}}},
      "action":{"default_popup":"popup.html"},
      "background":{"service_worker":"worker.js"},
      "content_scripts":[{"matches":["http://127.0.0.1/*"],"js":["page.js"]}]
    })";
    std::ofstream(localFolder / "popup.html") << "<!doctype html><title>Sample action</title>";
    // A message from a hidden document must not select it for the current-window query.
    std::ofstream(localFolder / "worker.js") << R"JS(
        let front, matches = 0, invalidActivation = false;
        let commands = 0;
        const removed = () => { commands += 100; };
        chrome.commands.onCommand.addListener(removed);
        chrome.commands.onCommand.removeListener(removed);
        chrome.commands.onCommand.addListener((name, tab) => {
            if (tab?.id !== front?.id || tab.incognito !== front.incognito || !tab.active) return;
            chrome.tabs.sendMessage(tab.id, name + ":" + (++commands), {frameId:0});
        });
        // An inline menu queries immediately on activation, before page scripts
        // send their first message. A negative ID throws synchronously in CEF.
        const checkActivation = id => {
            if (id < 0) invalidActivation = true;
            chrome.tabs.query({active:true, windowId:chrome.windows.WINDOW_ID_CURRENT}, ([tab]) => {
                if (!tab) return;
                try {
                    chrome.tabs.sendMessage(tab.id, "activation", {frameId:0}, () => void chrome.runtime.lastError);
                } catch { invalidActivation = true; }
            });
        };
        chrome.tabs.onActivated.addListener(info => checkActivation(info.tabId));
        chrome.tabs.onUpdated.addListener((id, change, tab) => { if (tab.active) checkActivation(id); });
        chrome.runtime.onMessage.addListener((msg, sender, reply) => {
            if (msg === "field") {
                const source = sender.tab;
                chrome.tabs.query({active:true, windowId:chrome.windows.WINDOW_ID_CURRENT}, ([tab]) => {
                    if (tab?.id !== source.id || tab.url !== source.url || tab.incognito !== source.incognito) return;
                    chrome.tabs.sendMessage(tab.id, tab.incognito ? "private" : "regular", {frameId:sender.frameId});
                });
                reply("queued");
                return;
            }
            if (msg === "front") {
                front = sender.tab;
                reply("ready");
                return;
            }
            reply("running");
            if (!front || sender.tab.id === front.id) return;
            chrome.tabs.query({active:true, windowId:chrome.windows.WINDOW_ID_CURRENT}, ([tab]) => {
                matches = tab?.id === front.id && tab.url === front.url ? matches + 1 : 0;
                if (matches === 3 && !invalidActivation) chrome.tabs.sendMessage(front.id, "matched", {frameId:0});
            });
        });
    )JS";
    std::ofstream(localFolder / "page.js") << R"JS(
        if (location.search === "?field") {
            document.title = "injected";
            const field = document.createElement("input");
            document.body.appendChild(field);
            chrome.runtime.onMessage.addListener(label => {
                if (label === "activation") return;
                field.value = label;
                document.title = field.value;
            });
            setInterval(() => chrome.runtime.sendMessage("field"), 200);
        } else if (location.search === "?front") {
            chrome.runtime.onMessage.addListener(msg => { if (msg !== "activation") document.title = msg; });
            chrome.runtime.sendMessage("front");
        } else {
            const ping = () => chrome.runtime.sendMessage("background", msg => { document.title = msg; });
            ping();
            setInterval(ping, 250);
        }
    )JS";
    auto localJob = std::make_shared<LocalExtensionInstall>(localFolder,registry,[] {});
    if (!until([&] { localJob->advance(); return localJob->finished(); }) || !localJob->error().empty()) {
        std::cerr << "Local extension install: " << localJob->error() << '\n';
        return fail("Local extension folder did not install");
    }
    auto managed = std::find_if(registry->extensions().begin(),registry->extensions().end(),
        [](const auto& ext) { return ext.name=="Managed local fixture"; });
    if (managed == registry->extensions().end() || !managedExtensionDirectory(managed->path) ||
        !fs::is_regular_file(fs::path(managed->path)/"manifest.json"))
        return fail("Local extension was not copied to the managed profile");
    auto managedId = managed->id;
    if (const char *fixture = std::getenv("SAFARIUM_EXTENSION_FIXTURE")) {
        if (!app.extensionStore().load()) return fail("Could not read the managed command fixture");
        ++app.browserProfile()->extensionsRevision;
        app.setViewport(1200, 800);
        auto& toolbar = app.toolbar();
        app.navigateActiveTab(std::string(fixture) + "?background");
        if (!until([&] { return toolbar.tabs[toolbar.selected].title == "running"; }))
            return fail("Extension worker did not receive the initial content message");
        toolbar.newTab();
        app.navigateActiveTab(std::string(fixture) + "?front");
        if (!until([&] { return toolbar.tabs[toolbar.selected].title == "matched"; }))
            return fail("Current-window messages did not reach the selected document");

        auto shortcut = [&](char ch, uint32_t code = 0) {
            auto key = InputEvent::signal(InputEvent::KeyDown);
            key.cmd = key.shift = true;
            key.ch = ch;
            key.keyCode = code;
            app.onInput(key);
        };
        auto delivered = [&](const char* title) {
            return until([&] { return toolbar.tabs[toolbar.selected].title == title; });
        };
        app.setSidebarOpen(false, true);
        shortcut('L');
        if (app.isSidebarOpen() || !delivered("autofill_login:1"))
            return fail("An assigned extension shortcut went to the sidebar or missed the selected page");
        shortcut('l');
        if (!delivered("autofill_login:2")) return fail("A second autofill command did not arrive exactly once");
        shortcut('(', 25); // macOS Shift-9
        if (!delivered("generate_password:3")) return fail("Shifted digit did not reach the command listener");
        shortcut('Y');
        if (app.activeExtensionPopupName() != "Managed local fixture")
            return fail("Action shortcut did not open the extension");
        if (!until([&] {
                DrawList frame;
                app.buildDrawList(frame, renderer);
                return app.hasExtensionPopupFrame();
            })) return fail("Action shortcut did not display its popup content");
        app.setExtensionPopoverIdx(-1);
        auto bind = [&](const std::string& key) {
            return change("shortcut update", [&](auto done) {
                engine.extensionDetails(managedId, {}, {{"autofill_login", key}}, done);
            });
        };
        if (!bind("Command+Shift+U")) return fail("Could not reassign extension command");
        shortcut('L');
        if (!app.isSidebarOpen()) return fail("Reassigning a shortcut did not restore Show Sidebar");
        app.setSidebarOpen(false, true);
        shortcut('U');
        if (!delivered("autofill_login:4")) return fail("Reassigned shortcut did not reach the active document");
        if (!bind("")) return fail("Could not clear extension command");
        shortcut('U');
        shortcut('L');
        if (!app.isSidebarOpen()) return fail("Cleared shortcut fell back to the extension default");
        app.setSidebarOpen(false, true);
        if (!bind("Ctrl+Shift+L")) return fail("Could not restore extension command");
        shortcut('L');
        if (!delivered("autofill_login:5")) return fail("Restoring a command duplicated or lost an event");

        const std::string fieldURL = std::string(fixture) + "?field";
        app.navigateActiveTab(fieldURL);
        if (!until([&] { return toolbar.tabs[toolbar.selected].title == "regular"; }))
            return fail("The regular test field did not receive its own response");
        auto setPrivate = [&](bool allow) {
            if (!change("fixture private access", [&](auto done) {
                    engine.setExtensionPrivateAccess(managedId, allow, done);
                }) || !registry->setAllowInPrivate(managedId, allow)) return false;
            extensions::reloadRegistry();
            return true;
        };
        auto checkPrivate = [&](const std::string& url, bool expectField) {
            SafariumApp window(true);
            window.setViewport(1200, 800);
            window.navigateActiveTab(url);
            auto& bar = window.toolbar();
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
            int stable = 0;
            while (std::chrono::steady_clock::now() < deadline && stable < 45) {
                window.tick(1.f / 60);
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.003, false);
                const auto& title = bar.tabs[bar.selected].title;
                if (title == "regular" || (!expectField && (title == "injected" || title == "private"))) break;
                stable = title == (expectField ? "private" : "Local test") ? stable + 1 : 0;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            window.closeWebTabs();
            return stable == 45;
        };
        if (!checkPrivate(fieldURL, false)) return fail("Private access was not off by default");
        if (!setPrivate(true) || !checkPrivate(fieldURL, true))
            return fail("The private field did not receive its own response");
        auto otherHost = fieldURL;
        otherHost.replace(otherHost.find("127.0.0.1"), 9, "localhost");
        if (!checkPrivate(otherHost, false)) return fail("The field script ran outside its host match");
        if (!setPrivate(false) || !checkPrivate(fieldURL, false))
            return fail("The private field remained accessible after revocation");
    }
    fs::remove_all(localFolder);
    if (!change("disable managed local fixture",[&](auto done){engine.setExtensionEnabled(managedId,false,done);}))
        return fail("Managed local extension could not be disabled");
    return 0;
}

// Exercise actual CEF callbacks using a local document and a second window
// model. The headless host records window requests without opening native windows.
static int exerciseTabs(SafariumApp& app, const fs::path& page, Renderer& renderer) {
    auto fail = [](const char* message) { std::cerr << message << '\n'; return 1; };
    // Keep independent navigation and gesture checks running on a material
    // mismatch. The test still fails if any toolbar layout misses its target.
    int materialFailure = 0;
#ifdef __APPLE__
    {
        ElementContext context{};
        context.vpW = app.windowConfig().defaultWidth;
        context.vpH = app.windowConfig().defaultHeight;
        context.displayHeadroom = 2.5f;
        const lg::Rect viewport{0,0,context.vpW,context.vpH};
        DrawList frame;
        frame.backdrop.viewportW = context.vpW;
        frame.backdrop.viewportH = context.vpH;
        frame.backdropRects.push_back(makeRectCmd(context,viewport,0,Vec4::hex(0xffffff)));
        DistractionDustOverlay dust;
        dust.spawnBurst({240,240,180,120},1,8721,2.3f);
        dust.draw(context,frame,viewport,1.15,2);
        HDRFrameStats stats;
        const bool requested = renderer.measureNextFrameHDR([&](HDRFrameStats result) { stats = result; });
        const bool rendered = requested && renderer.renderImmediate(frame,true);
        std::cout << "Distraction dust Metal peak " << stats.maxRGB << ", pixels above SDR " << stats.pixelsAboveSDR << '\n';
        if (!rendered || !stats.valid || stats.maxRGB <= 1.1f || stats.pixelsAboveSDR == 0)
            return fail("Distraction dust did not preserve HDR exposure in the Metal compositor");
    }
    {
        ElementContext context{};
        context.vpW = app.windowConfig().defaultWidth;
        context.vpH = app.windowConfig().defaultHeight;
        DrawList frame;
        frame.backdrop.viewportW = context.vpW;
        frame.backdrop.viewportH = context.vpH;
        frame.backdropRects.push_back(makeRectCmd(context, {0, 0, context.vpW, context.vpH}, 0,
                                                  Vec4::hex(0xffffff)));
        drawScrollEdgeEffect(context, frame, {0, 0, context.vpW, 74}, 22, Vec4::hex(0xffffff, .34f), .92f);
        drawTabTrack(context, frame, {120, 8, 480, 36});
        drawTabSurface(context, frame, {363, 11, 234, 30});
        if (frame.glassMain.size() != 3 ||
            frame.glassMain[0].refractionHeight != 0.f ||
            frame.glassMain[1].refractionHeight >= -.5f ||
            frame.glassMain[2].tabContact <= 0.f)
            return fail("Tab track must be rendered between the scroll-edge blur and the selected tab");
        auto capture = page.parent_path() / "tab-track-composition.png";
        if (!renderer.captureNextFrameToPNG(capture.string()) || !renderer.renderImmediate(frame, true))
            return fail("Could not capture the composed toolbar");
        auto image = loadImageFile(capture);
        if (!image) return fail("Could not read the composed toolbar capture");
        const auto pixels = image.pixels();
        auto luminance = [&](float x, float y) {
            const auto px = size_t(x * image.width() / context.vpW);
            const auto py = size_t(y * image.height() / context.vpH);
            const size_t offset = (py * image.width() + px) * 4;
            return (int(pixels[offset]) + int(pixels[offset + 1]) + int(pixels[offset + 2])) / 3;
        };
        if (luminance(60, 26) - luminance(180, 26) < 5)
            return fail("Recessed tab track lost visible contrast after the scroll-edge blur");

        // Standard chrome leaves a dark detail sharp. The refractive
        // viewport begins higher, at the bottom of the floating pills.
        frame.glassMain.clear();
        frame.backdropRects.push_back(makeRectCmd(context, {0, 52, context.vpW, 12}, 0, Vec4::hex(0)));
        auto captureEdge = [&](bool refractive, float frost = 0.f) {
            frame.glassMain.clear();
            frame.toolbarReflections.clear();
            drawToolbarBackdrop(context, frame, {0, 0, context.vpW, 52}, refractive, frost, {});
            if (!renderer.captureNextFrameToPNG(capture.string()) || !renderer.renderImmediate(frame, true))
                return Image{};
            return loadImageFile(capture);
        };
        const auto standard = captureEdge(false);
        frame.backdropRects.back().y -= toolbarGlassUnderlap;
        const auto glass = captureEdge(true);
        if (!standard || !glass) return fail("Could not capture both toolbar materials");
        auto redAt = [&](const Image& source, float y) {
            const auto row = size_t(y * source.height() / context.vpH);
            return int(source.pixels()[(row * source.width() + source.width() / 2) * 4]);
        };
        if (redAt(standard, 53) > 5 || redAt(standard, 65) < 250)
            return fail("Standard toolbar softened page pixels below the seam");
        if (redAt(standard, 50) - redAt(glass, 50) < 30 || redAt(glass, 79) < 250)
            return fail("Refractive toolbar did not bend page content within its fade region");
        // A neutral stripe must stay neutral as it crosses the lens. A
        // second copy of the edge would leave a dark line below y=56.
        const auto glassPixels = glass.pixels();
        for (int row = int(43 * glass.height() / context.vpH); row < 70 * glass.height() / context.vpH; ++row) {
            const size_t pixel = (size_t(row) * glass.width() + glass.width() / 2) * 4;
            if (std::abs(int(glassPixels[pixel]) - int(glassPixels[pixel + 2])) > 24)
                return fail("Refractive toolbar split a neutral edge into colored outlines");
        }
        if (redAt(glass, 63) < 238)
            return fail("Refractive toolbar retained a second copy of the original edge");
        // Scroll a stripe up behind the track. Its reflection must move
        // down within the upper 8pt while the direct image moves up.
        frame.backdropRects.back() = makeRectCmd(context, {0, 30, context.vpW, 6}, 0, Vec4::hex(0));
        const auto before = captureEdge(true);
        frame.backdropRects.back().y -= 12;
        const auto after = captureEdge(true);
        if (!before || !after || redAt(standard, 3) < 245 ||
            redAt(before, 1.5f) > 85 || redAt(before, 5.5f) < 200 ||
            redAt(after, 1.5f) < 200 || redAt(after, 5.5f) > 85 ||
            redAt(before, 33) >= redAt(after, 33) || redAt(after, 21) >= redAt(before, 21)) {
            std::cerr << "Upper refl diag: std3=" << redAt(standard,3)
                      << " b1.5=" << redAt(before,1.5f) << " b5.5=" << redAt(before,5.5f)
                      << " a1.5=" << redAt(after,1.5f) << " a5.5=" << redAt(after,5.5f)
                      << " b33=" << redAt(before,33) << " a33=" << redAt(after,33)
                      << " b21=" << redAt(before,21) << " a21=" << redAt(after,21) << '\n';
            return fail("Upper toolbar reflection did not move opposite the page");
        }

        // The same 6pt stripe passes through both the body and the reflected lip.
        const auto medium = captureEdge(true, 10);
        const auto heavy = captureEdge(true, 24);
        if (!medium || !heavy) return fail("Could not capture toolbar frost levels");
        for (float y : {5.5f, 21.f}) {
            const int clear = redAt(after, y);
            const int mid = redAt(medium, y);
            const int full = redAt(heavy, y);
            std::cout << "Toolbar frost 0/10/24 at y=" << y << " " << clear << "/" << mid << "/" << full << '\n';
            if (clear > 5 || mid < clear + 10 || full < mid + 10)
                return fail("Frost must soften both the reflection and the toolbar progressively");
        }
        if (redAt(heavy, 79) != redAt(after, 79))
            return fail("Frost leaked outside the toolbar feather");
        // The Default material uses a fixed Gaussian with sigma 18pt.
        // The Liquid Glass slider should have no effect on this profile.
        const auto frosted = captureEdge(false, 0);
        const auto frostedMax = captureEdge(false, 24);
        frame.backdropRects.back() = makeRectCmd(context, {context.vpW * .5f - 3, 0, 6, context.vpH}, 0, Vec4::hex(0));
        const auto rotated = captureEdge(false, 0);
        if (!frosted || !frostedMax || !rotated) return fail("Could not capture Default Gaussian stripes");
        const int horizontal = redAt(rotated, 21);
        const int vertical = redAt(frosted, 21);
        std::cout << "Gaussian stripe horizontal " << horizontal << ", vertical " << vertical << '\n';
        if (std::abs(horizontal - vertical) > 5 || std::abs(vertical - 221) > 6 ||
            redAt(frostedMax, 21) != vertical || redAt(frosted, 3) <= vertical)
            return fail("Toolbar frost does not match the Gaussian stripe response on both axes");

        // At the top rim the track bends the blue band into view. At its
        // center the label background transmits a fraction of the page color.
        frame.backdropRects.back() = makeRectCmd(context, {0, 14, context.vpW, 24}, 0, Vec4::hex(0x4285f4));
        frame.glassMain.clear();
        frame.toolbarReflections.clear();
        drawToolbarBackdrop(context, frame, {0, 0, context.vpW, 52}, true, 10, Vec4::hex(0xededf0, .06f));
        drawTabTrack(context, frame, {120, 8, 480, 36});
        if (!renderer.captureNextFrameToPNG(capture.string()) || !renderer.renderImmediate(frame, true))
            return fail("Could not capture the refractive tab track");
        const auto trackImage = loadImageFile(capture);
        if (!trackImage) return fail("Missing tab track capture");
        auto blueContrast = [&](float x, float y) {
            const size_t col = size_t(x * trackImage.width() / context.vpW);
            const size_t row = size_t(y * trackImage.height() / context.vpH);
            const size_t offset = (row * trackImage.width() + col) * 4;
            const auto rgba = trackImage.pixels();
            return int(rgba[offset + 2]) - int(rgba[offset]);
        };
        const float transmitted = blueContrast(260, 26);
        const float exposed = blueContrast(60, 26);
        if (exposed < 115 || transmitted < .32f * exposed || transmitted > .48f * exposed)
            return fail("Toolbar lost the color contrast between the lens and the tab track");
        if (blueContrast(260, 10) <= blueContrast(60, 10) + 5)
            return fail("Tab track rim did not refract the band underneath it");
        // Read the FP16 target before PNG conversion clips extended white.
        context.windowActive = true;
        auto toolbarPeak = [&](bool liquid, float headroom, bool track, float frost = 10.f) {
            context.displayHeadroom = headroom;
            frame.glassMain.clear();
            frame.toolbarReflections.clear();
            drawToolbarBackdrop(context, frame, {0, 0, context.vpW, 52}, liquid, frost, {});
            if (track) drawTabTrack(context, frame, {120, 8, 480, 36});
            HDRFrameStats stats{};
            if (!renderer.measureNextFrameHDR([&](HDRFrameStats s) { stats = s; }) ||
                !renderer.renderImmediate(frame, true) || !stats.valid) return -1.f;
            return stats.maxRGB;
        };
        const float body = toolbarPeak(true, 2.f, false);
        const float rim = toolbarPeak(true, 2.f, true);
        const float sdr = toolbarPeak(true, 1.f, true);
        const float standardPeak = toolbarPeak(false, 2.f, true);
        std::cout << "Toolbar FP16 body " << body << ", rim " << rim
                  << ", SDR " << sdr << ", default " << standardPeak << '\n';
        for (float frost : {0.f, 24.f}) {
            const float peak = toolbarPeak(false, 2.f, false, frost);
            if (peak < .99f || peak > 1.f) return fail("Default toolbar frost exceeded SDR white");
        }
        if (body < 1.075f || body > 1.09f || rim < 1.16f || rim > 1.20f ||
            sdr < .99f || sdr > 1.f || standardPeak < .99f || standardPeak > 1.f)
            return fail("Unexpected HDR range for the toolbar or its recessed track");
    }
#endif
    {
        // Start Page draws from the visual scroll offset while keeping the
        // logical content extent and keyboard scrolling bounded.
        const auto original = app.settingsStore().data().refractiveGlassToolbar;
        app.settingsStore().data().refractiveGlassToolbar = false;
        app.setViewport(1200, 800);
        auto draw = [&] {
            DrawList frame;
            app.buildDrawList(frame, renderer);
            return frame;
        };
        auto favoriteY = [](const DrawList& frame) {
            for (const auto& label : frame.texts)
                if (label.text == "Favorites") return label.y;
            return -1000.f;
        };
        auto scroll = [&](float dy, ScrollPhase phase, Vec2 point = {500, 400}) {
            auto event = InputEvent::signal(InputEvent::Scroll);
            event.x = point.x;
            event.y = point.y;
            event.dy = dy;
            event.precise = true;
            event.phase = phase;
            app.onInput(event);
        };
        auto settle = [&] {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(750);
            while (std::chrono::steady_clock::now() < deadline) {
                app.tick(1.f/120.f);
                std::this_thread::sleep_for(std::chrono::milliseconds(8));
            }
        };
        auto edge = [](const DrawList& frame) -> const GlassCmdGPU* {
            for (const auto& glass : frame.glassMain)
                if (glass.shapeCount == 1 && glass.refractionHeight == 0.f) return &glass;
            return nullptr;
        };
        auto restingTint = [](const DrawList& frame) {
            for (const auto& rect : frame.backdropRects)
                if (rect.x == 0 && rect.y == 0 && rect.w == 1200 && rect.h == Metrics::kToolbarHeight &&
                    rect.clipRect == Vec4{rect.x, rect.y, rect.w, rect.h} &&
                    rect.fillColor.x == 1 && rect.fillColor.y == 1 && rect.fillColor.z == 1)
                    return rect.fillColor.w;
            return 0.f;
        };
        const auto initial = draw();
        const float top = favoriteY(initial);
        if (top < 0) return fail("Start Page favorite layout missing");
        // The reference lifts a neutral 228 background by about eight levels.
        const float lift = (255.f - 228.f) * restingTint(initial);
        if (lift < 6 || lift > 9) return fail("Start Page toolbar brightness at rest");
        SafariumApp privateStart(true);
        privateStart.setViewport(1200, 800);
        DrawList privateFrame;
        privateStart.buildDrawList(privateFrame, renderer);
        if (std::abs(restingTint(privateFrame) - restingTint(initial)) > .001f)
            return fail("Private Start Page lost the regular resting toolbar tint");
        app.toolbar().focusAddress();
        const auto addressPoint = app.toolbar().tabRect(app.toolbar().selected).center();
        scroll(100.f, ScrollPhase::Began, addressPoint);
        const auto stretched = draw();
        const float expectedUpper = ElasticScrollEngine::hyperbolicElasticDelta(100.f, 800.f - Metrics::kToolbarHeight);
        if (std::abs((favoriteY(stretched) - top) - expectedUpper) > 2.f || !app.toolbar().editing())
            return fail("Start Page did not stretch while the address field was focused");
        scroll(0, ScrollPhase::Ended, addressPoint);
        settle();
        if (std::abs(favoriteY(draw()) - top) > 1.f || !app.toolbar().editing())
            return fail("Start Page did not rebound while preserving address focus");

        // On a viewport that fits all content, the bounded scroll stays at
        // zero even while the lower elastic displacement moves tiles up.
        app.setViewport(1200, 1600);
        const float fittedTop = favoriteY(draw());
        scroll(-200.f, ScrollPhase::Began);
        const auto fittedStretch = draw();
        const auto* fittedEdge = edge(fittedStretch);
        if (restingTint(fittedStretch) > .001f) return fail("Resting tint covered the scroll-edge material");
        if (favoriteY(fittedStretch) >= fittedTop - 24.f || !fittedEdge || fittedEdge->transparency > .01f)
            return fail("Start Page lower stretch lost scroll-edge glass while the content fit the viewport");
        if (fittedEdge->blurMix > .52f || fittedEdge->fillColor.w < .68f || fittedEdge->fillColor.x < .90f)
            return fail("Start Page scroll-edge blur must use a tight light frosted veil");
        scroll(0, ScrollPhase::Ended);
        settle();
        const auto returned = draw();
        if (std::abs(restingTint(returned) - restingTint(initial)) > .01f ||
            std::abs(favoriteY(returned) - fittedTop) > 1.f)
            return fail("Fitted Start Page failed to return to rest");

#ifdef __APPLE__
        // Leave room for a whole detent before the lower elastic boundary.
        app.setViewport(1200, 360);
        auto notch = InputEvent::signal(InputEvent::Scroll);
        notch.x = 500; notch.y = 280; notch.dy = -12;
        const float origin = favoriteY(draw());
        app.onInput(notch);
        float previous = origin;
        int moves = 0;
        for (int frame = 0; frame < 45; ++frame) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            app.tick(.01f);
            const float y = favoriteY(draw());
            if (y < previous - .1f) ++moves;
            previous = y;
        }
        std::cout << "Start Page wheel: " << moves << " moves, " << origin - previous << " points" << std::endl;
        if (moves < 3 || std::abs(origin - previous - 40.f) > 1)
            return fail("Start Page wheel tick jumped or lost travel");
        notch.dy = 12;
        app.onInput(notch);
        settle();
        if (std::abs(favoriteY(draw()) - origin) > 1)
            return fail("Start Page wheel did not return to its origin");
#endif
        app.setViewport(1200, 520);
        draw();
        scroll(-65.f, ScrollPhase::Began);
        if (favoriteY(draw()) >= top - 5.f || !app.toolbar().editing())
            return fail("Focused address panel blocked ordinary Start Page scrolling");
        scroll(0, ScrollPhase::Ended);
        auto escapeAddress = InputEvent::signal(InputEvent::KeyDown);
        escapeAddress.keyCode = KeyCode::Escape;
        app.onInput(escapeAddress);
        auto end = InputEvent::signal(InputEvent::KeyDown);
        end.keyCode = KeyCode::End;
        app.onInput(end);
        auto bottom = draw();
        const float bottomY = favoriteY(bottom);
        if (bottomY >= top - 1.f) return fail("Start Page fixture did not scroll to its lower edge");
        const auto* defaultEdge = edge(bottom);
        if (!defaultEdge || defaultEdge->shapes[0].radius > .5f ||
            std::abs(defaultEdge->shapes[0].hy * 2 - Metrics::kToolbarHeight) > 1.f)
            return fail("Default Start Page toolbar blur extended below the toolbar");
        if (!defaultEdge->toolbarSurface || defaultEdge->refractionAmount != 0.f ||
            defaultEdge->hdrMaxHeadroom > 1.f || defaultEdge->hdrHoverShine > 0.f || defaultEdge->hdrPressShine > 0.f)
            return fail("Default toolbar backdrop unexpectedly enabled glass HDR");
        app.toolbar().focusAddress();
        scroll(-100.f, ScrollPhase::Began);
        if (favoriteY(draw()) > bottomY - 10.f || !app.toolbar().editing())
            return fail("Focused address panel blocked Start Page lower elastic displacement");
        scroll(0, ScrollPhase::Ended);
        settle();
        if (std::abs(favoriteY(draw()) - bottomY) > 1.f)
            return fail("Start Page did not rebound from its lower edge");
        // Keep focus in the address field and reverse before each recoil
        // finishes. Tick between input and drawing so a stale spring is visible.
        const float travel = top - bottomY;
        const float overflow = 48.f;
        const float extension = ElasticScrollEngine::hyperbolicElasticDelta(overflow, 520.f - Metrics::kToolbarHeight);
        scroll(-overflow, ScrollPhase::Began);
        for (int pass = 0; pass < 6; ++pass) {
            const float direction = pass % 2 == 0 ? 1.f : -1.f;
            const bool retouch = pass % 3 != 0;
            if (retouch) {
                scroll(0, ScrollPhase::Ended);
                app.tick(1.f / 120.f);
                scroll(0, ScrollPhase::Began);
            }
            const float target = direction > 0 ? top : bottomY;
            const float distance = std::abs(target - favoriteY(draw()));
            if (distance < travel) return fail("Start Page reversal started inside the page");
            scroll(direction * (distance + overflow), ScrollPhase::Changed);
            app.tick(1.f / 120.f);
            const float pastEdge = direction * (favoriteY(draw()) - target);
            if (std::abs(pastEdge - extension) > 2.f || !app.toolbar().editing())
                return fail("Start Page lost displacement on a rapid edge-to-edge reversal");
        }
        scroll(0, ScrollPhase::Ended);
        settle();
        scroll(20.f, ScrollPhase::Began);
        scroll(0, ScrollPhase::Ended);
        if (favoriteY(draw()) <= bottomY + 10.f)
            return fail("Start Page did not move away from its lower edge");
        scroll(-70.f, ScrollPhase::MomentumBegan);
        if (favoriteY(draw()) >= bottomY - 1.f)
            return fail("Start Page paused at its lower edge before bouncing");
        scroll(25.f, ScrollPhase::MomentumChanged);
        scroll(0, ScrollPhase::MomentumEnded);
        settle();
        if (favoriteY(draw()) <= bottomY + 10.f || !app.toolbar().editing())
            return fail("Immediate opposite momentum failed to leave the lower edge");
        app.settingsStore().data().refractiveGlassToolbar = true;
        auto refractive = draw();
        if (refractive.toolbarReflections.empty() || refractive.toolbarReflections.front().fadeBottom <= .5f)
            return fail("Refractive toolbar lost its optional soft edge");
        app.settingsStore().data().refractiveGlassToolbar = original;
        app.onInput(escapeAddress);
        end.keyCode = KeyCode::Home;
        app.onInput(end);
        app.setViewport(1200, 800);
        draw();
    }
    {
        BrowserToolbar toolbar;
        safarium::ToolbarCustomizationStore customization(false, false);
        toolbar.customization = &customization;
        toolbar.layout(950, 700);
        toolbar.toolTipDelay = .1f;
        toolbar.drawAddressContent = [](const ElementContext&, DrawList&, lg::Rect) {};
        const auto point = toolbar.actionButtonFrame(safarium::ToolbarItem::newTab).center();
        auto hover = InputEvent::signal(InputEvent::MouseMove);
        hover.x = point.x;
        hover.y = point.y;
        toolbar.input(hover);
        ElementContext context{};
        context.vpW = 950;
        context.vpH = 700;
        auto tooltipVisible = [&] {
            for (int i = 0; i < 24; ++i) toolbar.tick(.016f);
            DrawList frame;
            toolbar.draw(context, frame, renderer);
            return std::any_of(frame.texts.begin(), frame.texts.end(), [](const auto& label) {
                return label.text == "New tab";
            });
        };
        if (!tooltipVisible()) return fail("Toolbar tooltip did not appear before address editing");
        toolbar.focusAddress();
        if (tooltipVisible()) return fail("Toolbar tooltip covered the address suggestions");
        auto escape = InputEvent::signal(InputEvent::KeyDown);
        escape.keyCode = KeyCode::Escape;
        toolbar.input(escape);
        if (!tooltipVisible()) return fail("Toolbar tooltip did not return after the address panel closed");
    }
    {
        BrowserToolbar reorder;
        reorder.tabs = {{"First", "https://first.example"}, {"Drag Me", "https://second.example"},
                        {"Third", "https://third.example"}};
        reorder.layout(1200,800);
        ElementContext context{};
        context.vpW = 1200; context.vpH = 800;
        auto position = [&]() {
            DrawList frame;
            reorder.draw(context,frame,renderer);
            // Picking up a background tab selects it. The selected pill
            // shows the host where the inactive tab showed the title.
            for (const auto& text : frame.texts)
                if (text.text == "second.example" || text.text == "Drag Me") return text.x;
            return -1.f;
        };
        auto event = InputEvent::signal(InputEvent::MouseDown);
        event.x = reorder.tabRect(1).center().x;
        event.y = 26;
        reorder.input(event);
        event.type = InputEvent::MouseMove;
        event.x = reorder.tabRect(2).center().x - 20;
        reorder.input(event);
        reorder.tick(.1f);
        event.type = InputEvent::MouseUp;
        reorder.input(event);
        if (reorder.tabs[2].title != "Drag Me") return fail("In-track release reorders tab identity");
        const float release = position();
        reorder.tick(.10f);
        const float settling = position();
        reorder.tick(.17f);
        const float settled = position();
        if (release < 0 || settled - release <= 2 || settling <= release || settled < settling)
            return fail("In-track release must interpolate from the dragged card to its final slot");
    }
    {
        BrowserToolbar start;
        safarium::ToolbarCustomizationStore customization(false, false);
        start.customization = &customization;
        start.layout(1200, 800);
        start.focusAddress();
        ElementContext context{};
        context.vpW = 1200;
        context.vpH = 800;
        for (float headroom : {1.f, 2.5f}) {
            context.displayHeadroom = headroom;
            DrawList frame;
            start.draw(context, frame, renderer);
            for (auto point : {start.sidebarGroup().frame.center(), start.downloadButton().center(),
                               start.actionButtonFrame(safarium::ToolbarItem::privacyReport).center()}) {
                bool found = false;
                for (const auto& glass : frame.glassMain) {
                    const auto& shape = glass.shapes[0];
                    if (glass.shapeCount != 1 || glass.refractionHeight <= 0 ||
                        std::abs(shape.cx - point.x) > shape.hx || std::abs(shape.cy - point.y) > shape.hy) continue;
                    found = true;
                    if (glass.faceWhite <= 1.f || (glass.hdrRestingExposure > 1.f) != (headroom > 1.f))
                        return fail("Editing on Start Page must preserve the light toolbar button material");
                }
                if (!found) return fail("Missing glass group on Start Page");
            }
        }
    }
    {
        BrowserToolbar hdr;
        hdr.tabs.front().address = "https://example.test/";
        ElementContext context{};
        context.vpW = 1200; context.vpH = 800;
        for (const auto* layout : {"compact", "separate", "vertical"}) {
            hdr.tabLayout = layout;
            hdr.layout(1200, 800);
            for (bool dark : {false, true}) {
                auto window = context;
                window.darkMode = dark;
                for (bool focused : {false, true}) {
                    hdr.input(InputEvent::signal(focused ? InputEvent::FocusGained : InputEvent::FocusLost));
                    DrawList state;
                    hdr.draw(window, state, renderer);
                    if (hdr.active() != focused) return fail("Toolbar focus did not change");
                    for (const auto& rect : state.backdropRects)
                        if (rect.w > 600 && rect.h <= 1 && std::abs(rect.y - Metrics::kToolbarHeight) <= 1)
                            return fail("Window focus added a divider under the toolbar");
                }
            }
            const auto anchor = hdr.tabRect(0).center();
            DrawList frame, reference;
            auto selected = [&]() -> const GlassCmdGPU* {
                for (const auto& glass : frame.glassMain) {
                    if (glass.shapeCount && glass.refractionHeight > .5f &&
                        std::abs(glass.shapes[0].cx - anchor.x) < 1.f &&
                        std::abs(glass.shapes[0].cy - anchor.y) < 1.f)
                        return &glass;
                }
                return nullptr;
            };
            context.displayHeadroom = 4.f;
            if (hdr.tabLayout == "compact") drawTabSurface(context, reference, hdr.tabRect(0).inset(3));
            else drawToolbarSurface(context, reference, hdr.tabRect(0));
            hdr.draw(context, frame, renderer);
            const auto* pill = selected();
            auto expected = reference.glassMain.back();
            // The compact light pill matches the 217-nit face / 260-nit lip PQ reference.
            // Separate and vertical layouts use the stock toolbar surface.
            if (hdr.tabLayout == "compact") {
                expected.hdrRestingExposure = 260.3f / 203.f;
                expected.hdrRestingRimStrength = .96f;
                expected.hdrRestingSheenOpacity = .26f;
            }
            if (!pill || pill->hdrRestingExposure != expected.hdrRestingExposure ||
                pill->hdrRestingRimStrength != expected.hdrRestingRimStrength ||
                pill->hdrRestingSheenOpacity != expected.hdrRestingSheenOpacity ||
                pill->hdrRestingExposure <= 1.f || pill->hdrRestingRimStrength <= 0.f || pill->tintColor.w > .001f)
                materialFailure = fail("Unfocused address pill has the wrong HDR material for this layout");
            auto holdAddress = InputEvent::signal(InputEvent::MouseDown);
            holdAddress.x = anchor.x;
            holdAddress.y = anchor.y;
            hdr.input(holdAddress);
            hdr.tick(.016f);
            frame.clear(); hdr.draw(context, frame, renderer);
            pill = selected();
            if (!pill || (pill->pressAmount > 0.f && pill->hdrPressShine > 0.f))
                return fail("Tab/address capsule must not show HDR press shine on mouse-down");
            hdr.input(InputEvent::signal(InputEvent::Cancel));
            hdr.tick(.016f);
            frame.clear(); hdr.draw(context, frame, renderer);
            pill = selected();
            if (!pill || pill->pressAmount > 0.f)
                return fail("Address capsule must clear press feedback on cancellation");
            context.displayHeadroom = 1.f;
            frame.clear(); hdr.draw(context, frame, renderer);
            pill = selected();
            if (!pill || pill->hdrRestingExposure != 1.f || pill->hdrDisplayHeadroom != 1.f)
                return fail("SDR address pill must not apply extended-range exposure");
            context.displayHeadroom = 4.f;
            hdr.focusAddress();
            frame.clear(); hdr.draw(context, frame, renderer);
            pill = selected();
            if (!pill || std::abs(pill->hdrRestingExposure - 260.3f / 203.f) > .01f ||
                pill->hdrRestingSheenOpacity < .24f || pill->hdrRestingRimStrength < .90f ||
                pill->hdrMaxHeadroom < 1.114f)
                return fail("Focused address field must keep calibrated HDR face and lip glow");
            auto escape = InputEvent::signal(InputEvent::KeyDown);
            escape.keyCode = KeyCode::Escape;
            hdr.input(escape);
        }
    }
    {
        BrowserToolbar toolbar;
        toolbar.tabs.front().address = "https://example.test/";
        toolbar.pageItems = {{"Reload Page", 1}};
        toolbar.layout(1200, 800);
        const auto tab = toolbar.tabRect(0);
        auto press = InputEvent::signal(InputEvent::MouseDown);
        press.x = tab.right() - 23; press.y = tab.center().y;
        toolbar.input(press);
        press.type = InputEvent::MouseUp;
        toolbar.input(press);
        if (!toolbar.menuOpen()) return fail("Page Menu fixture did not open");
        ElementContext context{};
        context.vpW = 1200; context.vpH = 800;
        DrawList frame;
        toolbar.draw(context, frame, renderer);
        for (const auto& text : frame.texts)
            if (text.text == "sf:chevron.down" && tab.contains({text.x,text.y}))
                return fail("Page Menu added a disclosure chevron to the address field");
        for (const auto& rect : frame.uiMainRects)
            if (rect.w == 24 && rect.h == 24 && rect.radius == 12 && tab.contains({rect.x + 12,rect.y + 12}))
                return fail("Page Menu added a circular background to the address field");
    }
    {
        BrowserToolbar single;
        single.layout(1200, 800);
        const auto start = single.tabRect(0).center();
        auto down = InputEvent::signal(InputEvent::MouseDown);
        down.x = start.x; down.y = start.y;
        single.input(down);
        auto moved = InputEvent::signal(InputEvent::MouseMove);
        moved.x = start.x + 20; moved.y = start.y + 180;
        single.input(moved);
        single.setReducedMotion(true);
        single.tick(.2f);
        DrawList frame, popup;
        frame.popupTarget = &popup;
        ElementContext context{};
        context.vpW = 1200; context.vpH = 800;
        single.draw(context, frame, renderer);
        const TabDrag original;
        if (!single.dragging() || !popup.popupIgnoresMouse ||
            std::abs(popup.popupFrame.w - (original.previewWidth + 24)) > .01f ||
            std::abs(popup.popupFrame.h - (original.previewHeight + 24)) > .01f)
            return fail("Single tab must use the original detached preview on a mouse-transparent external canvas even inside its source window");
        single.input(InputEvent::signal(InputEvent::Cancel));
        frame.clear(); popup.clear();
        single.draw(context, frame, renderer);
        if (single.dragging() || popup.popupFrame.w > 0)
            return fail("Cancelling the single tab drag must remove the external preview");
    }
    std::shared_ptr<SafariumApp> child;
    auto& bar = app.toolbar();
    auto until = [&](auto predicate) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (std::chrono::steady_clock::now() < deadline) {
            app.tick(1.f / 60);
            if (child) child->tick(1.f / 60);
            if (predicate()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };
    auto click = [&](int i) {
        auto point = bar.tabRect(i).center();
        auto ev = InputEvent::signal(InputEvent::MouseDown);
        ev.x = point.x;
        ev.y = point.y;
        ev.cmd = true;
        app.onInput(ev);
        ev.type = InputEvent::MouseUp;
        app.onInput(ev);
    };
    auto key = [&](char ch, bool shift = false, bool alt = false) {
        auto ev = InputEvent::signal(InputEvent::KeyDown);
        ev.cmd = true;
        ev.shift = shift;
        ev.alt = alt;
        ev.ch = ch;
        app.onInput(ev);
    };
    for (int i = 0; i < 2; ++i) {
        if (i) bar.newTab();
        app.navigateActiveTab("file://" + page.string());
        if (!until([&] { return !app.isActiveWebLoading() && bar.tabs[i].title == "Loaded"; }))
            return fail("Local document failed to load");
        app.executeActiveTabJs("document.title = 'Edited'");
        if (!until([&] { return bar.tabs[i].title == "Edited"; })) return fail("Title callback missing");
    }
    bar.newTab();
    app.selectTab(0);
    click(1);
    if (!until([&] { return bar.loadingProgressOpacity() < .01f; }))
        return fail("Previous navigation progress did not settle");
    key('r', true);
    for (int i = 0; i < 30; ++i) {
        app.tick(1.f / 60);
        if (app.isActiveWebLoading() || bar.loadingProgressOpacity() > .01f ||
            bar.tabs[0].title != "Edited" || bar.tabs[1].title != "Edited")
            return fail("Reader shortcut triggered a reload on a page without Reader support");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    key('r', false, true);
    if (!until([&] { return bar.loadingProgressOpacity()>0 && bar.loadingProgressFraction()>0; }))
        return fail("CEF explicit reload did not present the active tab progress bar");
    if (!until([&] { return !app.isActiveWebLoading() && bar.tabs[0].title == "Loaded"; }) ||
        bar.tabs[1].title != "Edited") return fail("Reload from origin should affect only the active tab");
    app.executeActiveTabJs("document.title = 'Edited'");
    if (!until([&] { return bar.tabs[0].title == "Edited"; })) return fail("Active tab did not update");
    key('r');
    if (!until([&] { return bar.tabs[0].title == "Loaded" && bar.tabs[1].title == "Loaded"; }))
        return fail("Ordinary reload should affect both selected tabs");

    {
        // Regression: reloading a painted page must hold the departing frame instead of flashing a blank canvas.
        const auto richPage = page.parent_path() / "rich-reload.html";
        std::ofstream(richPage) << "<!doctype html><title>Rich</title><body style='margin:0;background:#f5f5f7'>"
                                   "<div style='height:240px;background:#1d1d1f;color:#fff;font:700 48px sans-serif;padding:40px'>Store</div>"
                                   "<div style='height:400px;background:#0071e3'></div></body>";
        app.selectTab(2);
        app.navigateActiveTab("file://" + richPage.string());
        auto checkWebFrame = [&](bool& sawBlank) {
            DrawList list;
            app.buildDrawList(list, renderer);
            bool meaningful = false;
            for (const auto& img : list.images) {
                if (img.style.layer == ImageLayer::Backdrop && img.frame.w >= 200.f && img.frame.h >= 200.f && img.image) {
                    if (safarium::isMeaningfulThumbnailFrame(img.image)) meaningful = true;
                    else sawBlank = true;
                }
            }
            return meaningful;
        };
        bool preBlank = false;
        if (!until([&] { return !app.isActiveWebLoading() && bar.tabs[2].title == "Rich" && checkWebFrame(preBlank); }))
            return fail("Rich page did not paint a meaningful frame before reload");
        app.executeActiveTabJs("document.title = 'RichEdited'");
        if (!until([&] { return bar.tabs[2].title == "RichEdited"; })) return fail("Rich page title did not update");
        bool sawBlankDuringReload = false;
        key('r', false, true);
        if (!until([&] {
                checkWebFrame(sawBlankDuringReload);
                return !app.isActiveWebLoading() && bar.tabs[2].title == "Rich";
            }))
            return fail("Rich page did not finish reloading");
        if (sawBlankDuringReload)
            return fail("Reload exposed a blank frame instead of holding the departing page");
        app.selectTab(0);
    }

    app.selectTab(1);
    app.executeActiveTabJs("window.liveMarker = 42; document.title = 'Ready'");
    if (!until([&] { return bar.tabs[1].title == "Ready"; })) return fail("Page did not become ready");
    app.toggleMuteTab(1);
    if (app.duplicateTab(1) != 3 || app.isTabMuted(3) || bar.tabs[3].pageIndicator)
        return fail("Duplicate should append without the source audio state");
    key('w');
    app.selectTab(0);
    bar.onTabDetach(1, {});
    if (bar.tabs.size() != 3) return fail("Failed window creation must leave the tab intact");
    app.onOpenWindow = [&](std::shared_ptr<PlatformApp> ptr, WindowKind) {
        child = std::static_pointer_cast<SafariumApp>(ptr);
        return true;
    };
    bar.onTabDetach(1, {});
    app.onOpenWindow = {};
    if (!child || child->toolbar().tabs.size() != 1 || !child->isTabMuted(0) ||
        bar.tabs.size() != 2 || bar.selected != 0) return fail("Incorrect state after tear-off");
    child->executeActiveTabJs("document.title = window.liveMarker === 42 ? 'Preserved' : 'Lost'");
    if (!until([&] { return child->toolbar().tabs[0].title == "Preserved"; }) ||
        bar.tabs[0].title != "Loaded") return fail("Transfer lost the live page or updated the wrong window");

    auto draw = [&]() {
        DrawList list;
        app.buildDrawList(list, renderer);
        return list;
    };
    auto hit = [&](float x, float y, bool ctrl = false) {
        auto e = InputEvent::signal(InputEvent::MouseDown);
        e.x = x;
        e.y = y;
        e.ctrl = ctrl;
        app.onInput(e);
        e.type = InputEvent::MouseUp;
        app.onInput(e);
    };
    auto special = [&](uint32_t code) {
        auto e = InputEvent::signal(InputEvent::KeyDown);
        e.keyCode = code;
        app.onInput(e);
    };
    auto type = [&](const char* text) {
        auto e = InputEvent::signal(InputEvent::KeyDown);
        e.text = text;
        app.onInput(e);
    };
    auto frameIs = [&](int w, int h) {
        draw();
        return app.activeWebFrameWidth() == w * 2 && app.activeWebFrameHeight() == h * 2;
    };
    app.setViewport(1200, 800);
    if (bar.favoritesBarVisible || !until([&] { return frameIs(1200, 748); }))
        return fail("Unexpected initial chrome height");
    app.setViewport(1100, 800);
    {
        // Before the next compositor paint, the previous surface must retain
        // its logical size and be clipped by the new viewport.
        const auto frame = draw();
        auto page = std::find_if(frame.images.begin(), frame.images.end(), [](const auto& image) {
            return image.image.width() == 2400 && image.image.height() == 1496;
        });
        if (page == frame.images.end() || page->frame.w != 1200 || page->frame.h != 748 ||
            page->style.clipRect.z != 1100)
            return fail("Resize stretched the previous Chromium surface");
    }
    if (!until([&] { return frameIs(1100, 748); })) return fail("Chromium did not repaint at the new size");
    app.setViewport(1200, 800);
    if (!until([&] { return frameIs(1200, 748); })) return fail("Chromium did not restore the viewport");
    key('b', true);
    if (!until([&] { return child->toolbar().favoritesBarVisible && frameIs(1200, 720); }) ||
        !BrowserSettingsStore().data().showFavoritesBar) return fail("Favorites preference or viewport");
    auto& preferences = app.settingsStore().data();
    preferences.tabLayout = "separate";
    if (!until([&] { return frameIs(1200,682) && child->toolbar().tabLayout == "separate"; }))
        return fail("Separate layout did not reserve 38pt with favorites or propagate to child");
    if (!bar.separateTabRect || bar.separateTabRect(0).h <= 0) return fail("Separate strip has no tab targets");
    auto second = bar.separateTabRect(1).center();
    hit(second.x,second.y);
    if (bar.selected != 1) return fail("Separate strip did not select second tab");
    auto first = bar.separateTabRect(0).center();
    hit(first.x,first.y);
    if (bar.selected != 0) return fail("Separate strip did not restore first tab");
    preferences.tabLayout = "vertical";
    if (!until([&] { return frameIs(1148,720); })) return fail("Vertical rail did not reserve 52pt");
    auto railMatchesToolbar = [&](float left) {
        const auto frame = draw();
        const GlassCmdGPU *rail = nullptr, *top = nullptr;
        for (const auto& glass : frame.glassMain) {
            if (glass.refractionHeight != 0 || glass.shapeCount != 1) continue;
            const auto& shape = glass.shapes[0];
            if (shape.cx == left + 26 && shape.hx == 26 && shape.cy - shape.hy == 0 && shape.hy >= 400)
                rail = &glass;
            if (shape.cx - shape.hx == left + 52 && shape.cy - shape.hy == 0 && shape.hx > 400)
                top = &glass;
        }
        return rail && top && rail->blurMix == top->blurMix && rail->refractionAmount == top->refractionAmount &&
               rail->fillColor.x == top->fillColor.x && rail->fillColor.y == top->fillColor.y &&
               rail->fillColor.z == top->fillColor.z && rail->fillColor.w == top->fillColor.w;
    };
    if (!railMatchesToolbar(0)) return fail("Vertical rail did not share the toolbar glass");
    hit(26,114);
    if (bar.selected != 1) return fail("Vertical tab did not activate");
    hit(26,78);
    if (bar.selected != 0) return fail("Vertical rail did not restore first tab");
    app.setSidebarOpen(true,true);
    if (!until([&] { return frameIs(908,720); })) return fail("Rail must remain visible beside sidebar");
    if (!railMatchesToolbar(240)) return fail("Vertical glass did not move with the sidebar");
    app.setSidebarOpen(false,true);
    preferences.cmdNumberSwitch = false;
    app.tick(.016f);
    key('2');
    if (bar.selected != 0) return fail("Disabled number shortcut still switched tabs");
    preferences.cmdNumberSwitch = true;
    preferences.tabLayout = "compact";
    if (!until([&] { return frameIs(1200,720); })) return fail("Switching back left stale rail or strip insets");
    auto list = draw();
    int visible = 0;
    for (const auto& label : list.texts)
        if (label.y == 66 && label.text.starts_with("Local favorite ")) ++visible;
    if (!visible || visible >= 20) return fail("Expected visible and overflow favorites");
    key('f');
    type("Local");
    key('f');
    type("test");
    if (!app.isFindBarOpen() || app.findBarQuery() != "test" ||
        !until([&] { return frameIs(1200, 677); })) {
        std::cerr << "Find fixture: open=" << app.isFindBarOpen() << " query=" << app.findBarQuery()
                  << " frame=" << app.activeWebFrameWidth() << "x" << app.activeWebFrameHeight() << '\n';
        return fail("Find must refocus and reserve 43 points");
    }
    if (!until([&] {
        auto frame = draw();
        for (const auto& label : frame.texts) if (label.text == "1 of 1") return true;
        return false;
    })) return fail("Find result from Chromium missing");
    {
        auto findLabel = [&](const std::string& text) {
            for (const auto& label : draw().texts)
                if (label.tier == 2 && label.text == text) return Vec2{label.x, label.y};
            return Vec2{-1, -1};
        };
        for (int i = 0; i < 12; ++i) app.tick(1.f / 60);
        const auto done = findLabel("Done");
        const auto match = findLabel("Contains");
        if (done.y != 101.5f || match.y != done.y) return fail("Find controls not centered in 43pt strip");
        hit(match.x + 8, match.y);
        if (!until([&] { return findLabel("Starts With").x > 0; }))
            return fail("Find match popup did not open");
        special(KeyCode::Escape);
        if (!app.isFindBarOpen()) return fail("Escape dismissed Find along with its match popup");
        // Dismissal retains the painted menu for its 150 ms fade.
        for (int i = 0; i < 10 && findLabel("Starts With").x > 0; ++i) app.tick(1.f / 60);
        if (!app.isFindBarOpen() || findLabel("Starts With").x > 0)
            return fail("Escape should close the match popup before the find bar");
        hit(done.x, done.y);
        if (app.isFindBarOpen()) return fail("Done did not close Find");
        app.tick(.05f);
        const auto pageEdge = [&] {
            const auto frame = draw();
            for (const auto& image : frame.images)
                if (image.image.width() == 2400 && image.image.height() >= 1354)
                    return image.frame.y;
            return -1.f;
        };
        const auto hiding = findLabel("Done");
        const float intermediate = pageEdge();
        if (intermediate <= 80 || intermediate >= 123 || std::abs(intermediate - hiding.y - 21.5f) > .01f)
            return fail("Page did not follow Find during dismissal");
        key('f');
        if (!app.isFindBarOpen() || hiding.y < 0 || findLabel("Done").y != hiding.y || pageEdge() != intermediate)
            return fail("Find did not reverse from its visible position");
        for (int i = 0; i < 12; ++i) app.tick(1.f / 60);
        if (findLabel("Done").y != done.y || app.findBarQuery() != "test")
            return fail("Find lost its position or query when reopened");
    }
    app.executeActiveTabJs("window.liveMarker = 7; document.onclick = e => document.title = 'Y' + e.clientY;"
                           "document.title = 'Listening'");
    if (!until([&] { return bar.tabs[0].title == "Listening"; })) return fail("Click listener not ready");
    hit(420, 163);
    if (!until([&] { return bar.tabs[0].title == "Y40"; })) return fail("Web click used wrong chrome inset");
    special(KeyCode::Escape);
    float previousEdge = 123.f;
    for (int i = 0; i < 10; ++i) {
        app.tick(1.f / 60);
        const auto frame = draw();
        auto page = std::find_if(frame.images.begin(), frame.images.end(), [](const auto& image) {
            return image.image.width() == 2400 && image.image.height() >= 1354;
        });
        if (page == frame.images.end() || page->frame.y > previousEdge || page->frame.y < 80.f ||
            previousEdge - page->frame.y > 16.f || page->style.clipRect.y != page->frame.y)
            return fail("Find dismissal jumped or clipped the page incorrectly");
        previousEdge = page->frame.y;
    }
    if (previousEdge != 80.f) return fail("Find left a gap after Escape");
    if (app.isFindBarOpen() || !until([&] { return frameIs(1200, 720); })) return fail("Find did not release space");
    app.setWebFullscreen(true);
    if (!until([&] { return frameIs(1200, 800); })) return fail("Fullscreen must cover all chrome");
    hit(600, 26);
    if (!until([&] { return bar.tabs[0].title == "Y26"; })) return fail("Hidden toolbar consumed fullscreen input");
    auto pinch = InputEvent::signal(InputEvent::Magnify);
    pinch.phase = ScrollPhase::Began;
    pinch.x = 300; pinch.y = 200; pinch.magnification = .5f;
    const int originalZoom = app.zoomPercent();
    app.onInput(pinch);
    app.executeActiveTabJs("document.title = window.__sxVZ?.v3 ? 'Video zoom installed' : 'Missing video zoom'");
    if (!until([&] { return bar.tabs[0].title == "Video zoom installed"; }) || app.zoomPercent() != originalZoom)
        return fail("Fullscreen pinch should install the Swift script without changing website zoom");
    FullscreenZoom zoom;
    if (!zoom.input(pinch, 1200, 800).script.ends_with("Z.z(1.5,0.25,0.25,0);})();"))
        return fail("Fullscreen pinch anchor or scale");
    pinch.phase = ScrollPhase::Changed;
    pinch.magnification = 4;
    zoom.input(pinch, 1200, 800);
    if (zoom.scale() != 5) return fail("Fullscreen pinch cap");
    auto pan = InputEvent::signal(InputEvent::Scroll);
    pan.dx = 120; pan.dy = -80;
    if (zoom.input(pan, 1200, 800).consumed) return fail("Ordinary wheel pan should pass through");
    pan.precise = true;
    if (!zoom.input(pan, 1200, 800).script.ends_with(".pan(0.1,-0.1);")) return fail("Pointer-relative video panning");
    zoom.reset();
    pinch.magnification = -.5f;
    zoom.input(pinch, 1200, 800);
    if (zoom.scale() >= 1 || zoom.scale() < .82f || !zoom.input(pan, 1200, 800).consumed)
        return fail("Video pinch overshoot or drift suppression");
    pinch.phase = ScrollPhase::Ended;
    pinch.magnification = 0;
    if (!zoom.input(pinch, 1200, 800).script.ends_with(".z(1,0.25,0.25,1);") || zoom.scale() != 1)
        return fail("Video pinch release did not spring back");
    app.setWebFullscreen(false);
    auto magnify = [&](ScrollPhase phase, float delta) {
        auto e = InputEvent::signal(InputEvent::Magnify);
        e.phase = phase; e.x = 500; e.y = 350; e.magnification = delta; app.onInput(e);
    };
    const bool pinchGlass = preferences.refractiveGlassToolbar;
    preferences.showFavoritesBar = false;
    preferences.refractiveGlassToolbar = true;
    app.setViewport(1200, 800);
    if (!until([&] { return frameIs(1200, 756); })) return fail("Pinch glass viewport was not ready");
    app.executeActiveTabJs("const zoomBand=document.createElement('div');"
        "zoomBand.style.cssText='position:absolute;top:0;left:0;right:0;height:120px;background:#4285f4;z-index:999';"
        "document.body.append(zoomBand);window.scrollTo(0,0)");
    if (!until([&] {
        const auto frame = draw();
        for (const auto& call : frame.images) {
            if (call.image.width() != 2400 || call.image.height() != 1512) continue;
            const auto px = call.image.pixels();
            const auto i = (2400 * 96 + 1200) * 4;
            return px[i+2] > px[i]+100;
        }
        return false;
    })) return fail("Pinch glass band did not paint");
    {
        // Follow the live page from the toolbar into the grid, reverse past
        // full size, and let go. The web viewport itself must stay at 1x.
        auto overviewSurface = [&] {
            for (const auto& call : draw().images)
                if (call.style.layer == ImageLayer::Main && call.image.width() == 2400 &&
                    call.image.height() == 1512 && call.frame.x < 600 && std::abs(call.style.source.y - 16.f) < .1f)
                    return call.frame;
            return lg::Rect{};
        };
        magnify(ScrollPhase::Began, 0);
        magnify(ScrollPhase::Changed, -.01f);
        const auto start = overviewSurface();
        if (!bar.overviewActive || start.w != 1200 || start.y != 52)
            return fail("Overview should start at the visible web rows below the toolbar");
        magnify(ScrollPhase::Changed, -.14f);
        const auto partial = overviewSurface();
        if (partial.w >= start.w || partial.x <= 0 || partial.y <= start.y)
            return fail("The web surface did not move toward its card");
        magnify(ScrollPhase::Changed, .49f);
        const auto stretched = overviewSurface();
        if (stretched.w < 1.4f*start.w || stretched.x >= 0 || stretched.y >= start.y)
            return fail("Reversing the pinch should expand beyond the page along the same path");
        magnify(ScrollPhase::Ended, 0);
        app.tick(.016f);
        const auto returning = overviewSurface();
        if (returning.w <= start.w || returning.w >= stretched.w || !bar.overviewActive)
            return fail("Releasing the enlarged page should ease back before restoring the toolbar");
        for (int i = 0; i < 20; ++i) app.tick(.016f);
        if (app.isTabOverviewOpen() || bar.overviewActive || !frameIs(1200, 756))
            return fail("Overview did not return to the original live page");
    }
    const std::string cursorCSS = std::to_string(500.0 * 100 / originalZoom);
    app.executeActiveTabJs("window.__pinchCursorCSS=" + cursorCSS + ";"
                           "window.__pinchAnchorX=visualViewport.pageLeft+__pinchCursorCSS/visualViewport.scale;"
                           "document.title='Viewport anchor ready';");
    if (!until([&] { return bar.tabs[0].title == "Viewport anchor ready"; })) return fail("Pinch anchor setup failed");
    magnify(ScrollPhase::Began,0);
    for (int i = 0; i < 16; ++i) {
        magnify(ScrollPhase::Changed,.02f);
        app.tick(1.f/120);
        draw();
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
    app.executeActiveTabJs("(()=>{let n=180;function check(){if(visualViewport.scale>1.1 && visualViewport.pageLeft>5 && "
                           "Math.abs((__pinchAnchorX-visualViewport.pageLeft)*visualViewport.scale-__pinchCursorCSS)<15) document.title='Viewport zoomed';"
                           "else if(--n) requestAnimationFrame(check)}check()})()");
    if (!until([&] { return bar.tabs[0].title == "Viewport zoomed"; }) || app.zoomPercent() != originalZoom)
        return fail("Pinch should zoom the visual viewport toward the cursor without changing website zoom");
    magnify(ScrollPhase::Ended,0);
    if (!until([&] {
        const auto frame = draw();
        if (frame.toolbarReflections.empty()) return false;
        const auto shot = page.parent_path() / "pinch-glass-check.png";
        if (!renderer.captureNextFrameToPNG(shot.string()) || !renderer.renderImmediate(frame, true))
            return false;
        const auto loaded = loadImageFile(shot);
        if (!loaded || loaded.width() < 200 || loaded.height() < 120) return false;
        const auto px = loaded.pixels();
        // Sample inside the top reflected lip above the pills (x = w/2, y = 12px = 6pt) where the #4285f4 blue band reflects!
        const int sx = loaded.width() / 2;
        for (int sy : {6, 10, 14, 92}) {
            const size_t idx = (size_t(sy) * size_t(loaded.width()) + size_t(sx)) * 4u;
            if (idx + 3 < px.size() && int(px[idx + 2]) > int(px[idx]) + 25) return true;
        }
        return false;
    })) return fail("Pinch lost page pixels behind the glass");
    app.executeActiveTabJs("zoomBand.remove()");
    key('0');
    app.executeActiveTabJs("(()=>{let n=180;function check(){if(visualViewport.scale===1) document.title='Viewport reset';"
                           "else if(--n) requestAnimationFrame(check)}check()})()");
    if (!until([&] { return bar.tabs[0].title == "Viewport reset"; })) return fail("Zoom reset must also reset visual viewport");
    preferences.showFavoritesBar = true;
    preferences.refractiveGlassToolbar = pinchGlass;
    app.setViewport(1200, 800);
    if (!until([&] { return frameIs(1200, 720); })) return fail("Pinch viewport did not restore");
    app.executeActiveTabJs("window.pinchCanvas=document.createElement('canvas');"
                           "pinchCanvas.style='position:fixed;inset:0;width:100%;height:100%;z-index:1000';"
                           "document.body.append(pinchCanvas);window.pinchWheels=0;"
                           "pinchCanvas.addEventListener('wheel',e=>{if(e.ctrlKey)++window.pinchWheels});"
                           "requestAnimationFrame(()=>document.title='Canvas ready');");
    if (!until([&] { return bar.tabs[0].title == "Canvas ready"; })) return fail("Page-owned pinch setup failed");
    auto canvasMove = InputEvent::signal(InputEvent::MouseMove);
    canvasMove.x = 560; canvasMove.y = 400;
    app.onInput(canvasMove);
    for (int i = 0; i < 30; ++i) { app.tick(1.f/120); std::this_thread::sleep_for(std::chrono::milliseconds(8)); }
    canvasMove.x = 500; canvasMove.y = 350;
    app.onInput(canvasMove);
    magnify(ScrollPhase::MayBegin,0);
    for (int i = 0; i < 30; ++i) { app.tick(1.f/120); std::this_thread::sleep_for(std::chrono::milliseconds(8)); }
    app.executeActiveTabJs("window.canvasInitialScale=visualViewport.scale;document.title='Canvas scale ready';");
    if (!until([&] { return bar.tabs[0].title == "Canvas scale ready"; })) return fail("Canvas scale setup failed");
    magnify(ScrollPhase::Began,0);
    for (int i = 0; i < 5; ++i) {
        magnify(ScrollPhase::Changed,.02f);
        app.tick(1.f/120);
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
    magnify(ScrollPhase::Ended,0);
    app.executeActiveTabJs("(()=>{let n=180;function check(){if(pinchWheels>0&&Math.abs(visualViewport.scale-canvasInitialScale)<.001)"
                           "document.title='Canvas threshold preserved';else if(--n)requestAnimationFrame(check);"
                           "else document.title='Canvas wheel count '+pinchWheels+' scale '+visualViewport.scale+' initial '+canvasInitialScale}check()})()");
    if (!until([&] { return bar.tabs[0].title == "Canvas threshold preserved" || bar.tabs[0].title.starts_with("Canvas wheel count"); }) ||
        bar.tabs[0].title != "Canvas threshold preserved") {
        std::cerr << bar.tabs[0].title << '\n';
        return fail("Page-owned pinch must deliver wheel input below Chromium's native zoom threshold");
    }
    app.executeActiveTabJs("pinchCanvas.remove();document.title='Canvas removed';");
    if (!until([&] { return bar.tabs[0].title == "Canvas removed"; })) return fail("Page-owned pinch cleanup failed");
    app.onInput(canvasMove);
    // A final compositor pinch update may arrive after the canvas wheel
    // callback. Reset the visual viewport before checking fixed page pixels.
    key('0');
    app.executeActiveTabJs("(()=>{let stable=0;function check(){"
                           "stable=visualViewport.scale===1 && visualViewport.offsetTop===0 ? stable+1 : 0;"
                           "if(stable>=3)document.title='Wheel viewport ready';else requestAnimationFrame(check)"
                           "}check()})()");
    if (!until([&] { return bar.tabs[0].title == "Wheel viewport ready"; }))
        return fail("Canvas pinch left a non-default visual viewport");
    app.executeActiveTabJs("document.body.style.minHeight='4000px'; window.scrollTo(0,1000);"
                           "requestAnimationFrame(()=>requestAnimationFrame(()=>{"
                           "addEventListener('scroll',()=>{if(scrollY>1000)document.title='Focused wheel moved'},{once:true});"
                           "document.title='Ready for focused wheel'}));");
    if (!until([&] { return bar.tabs[0].title == "Ready for focused wheel"; })) return fail("Focused wheel setup failed");
    // Keep the page wheel probe outside the focused popover. A gesture
    // inside the panel moves its content while the page and glass stay put.
    auto wheel = [&](ScrollPhase phase, float delta, Vec2 point = {100, 350}) {
        auto event = InputEvent::signal(InputEvent::Scroll);
        event.precise = true; event.phase = phase; event.x = point.x; event.y = point.y; event.dy = delta;
        app.onInput(event);
    };
    bar.focusAddress();
    for (int i = 0; i < 12; ++i) app.tick(1.f / 60);
    auto favoritesY = [&] {
        for (const auto& label : draw().texts)
            if (label.tier == 2 && label.text == "Favorites") return label.y;
        return -1000.f;
    };
    const lg::Rect panel = bar.addressPanel();
    const float initialY = favoritesY();
    auto toggleAlpha = [&] {
        for (const auto& label : draw().texts)
            if (label.tier == 2 && label.text == "Show All") return label.color.w;
        return 0.f;
    };
    const float restingAlpha = toggleAlpha();
    auto togglePress = InputEvent::signal(InputEvent::MouseDown);
    togglePress.x = panel.right() - 80;
    togglePress.y = initialY;
    app.onInput(togglePress);
    if (restingAlpha <= 0 || toggleAlpha() >= restingAlpha * .8f)
        return fail("Favorites toggle did not dim on mouse down");
    togglePress.type = InputEvent::MouseMove;
    togglePress.x = panel.center().x;
    app.onInput(togglePress);
    if (toggleAlpha() != restingAlpha) return fail("Favorites toggle stayed dim after drag out");
    togglePress.type = InputEvent::MouseUp;
    app.onInput(togglePress);
    if (toggleAlpha() != restingAlpha) return fail("Drag out activated the Favorites toggle");
    wheel(ScrollPhase::Began, 100, panel.center());
    if (initialY < 0 || favoritesY() < initialY + 20 || bar.addressPanel().y != panel.y)
        return fail("Address panel did not stretch its contents independently");
    wheel(ScrollPhase::Ended, 0, panel.center());
    if (!until([&] { return std::abs(favoritesY() - initialY) < .1f; }))
        return fail("Address panel did not settle after release");
    wheel(ScrollPhase::Unspecified, -120);
    if (!until([&] { return bar.tabs[0].title == "Focused wheel moved"; }) || !bar.editing())
        return fail("Focused address panel blocked real Chromium wheel scrolling");
    app.executeActiveTabJs("window.scrollTo(0,4000);"
                           "requestAnimationFrame(()=>requestAnimationFrame(()=>document.title='At bottom'));");
    if (!until([&] { return bar.tabs[0].title == "At bottom"; })) return fail("Elastic scroll setup failed");
    float gesturePageTop = 80.f;
    auto pageOffset = [&] {
        const auto list = draw();
        for (const auto& image : list.images)
            if (image.image.width() == 2400 && image.image.height() == int((800.f - gesturePageTop) * 2.f))
                return image.frame.y - gesturePageTop;
        return 1000.f;
    };
    wheel(ScrollPhase::MayBegin, 0);
    // Let the renderer report the probed scroll position before contact.
    for (int i = 0; i < 12; ++i) { app.tick(1.f/120); std::this_thread::sleep_for(std::chrono::milliseconds(8)); }
    wheel(ScrollPhase::Began, -30);
    wheel(ScrollPhase::Changed, -70);
    const float stretch = pageOffset();
    if (stretch >= -10 || stretch < -100 || !bar.editing()) return fail("Focused address panel blocked Chromium elastic scrolling");
    wheel(ScrollPhase::Changed, 5);
    if (std::abs(pageOffset() - stretch - 5) > 1) return fail("Elastic reversal did not unwind one-to-one");
    wheel(ScrollPhase::Ended, 0);
    if (!until([&] { return std::abs(pageOffset()) < .01f; })) return fail("Elastic scroll did not settle back to the viewport");
    // Only the refractive material crosses the top of the web viewport.
    const bool originalGlass = preferences.refractiveGlassToolbar;
    preferences.refractiveGlassToolbar = true;
    preferences.showFavoritesBar = false;
    app.setViewport(1200, 800);
    gesturePageTop = Metrics::kToolbarHeight - toolbarGlassUnderlap;
    if (!until([&] { return frameIs(1200, int(800 - gesturePageTop)); })) return fail("Compact pull fixture did not resize");
    auto hasBlueRow = [&](int height, int row, int column = 1200) {
        const auto frame = draw();
        for (const auto& call : frame.images) {
            if (call.image.width() != 2400 || call.image.height() != height) continue;
            const auto pixels = call.image.pixels();
            const auto offset = (size_t(row) * 2400 + column) * 4;
            return pixels.size() >= offset + 4 && pixels[offset + 2] > pixels[offset] + 100;
        }
        return false;
    };
    // A bottom stretch translates the live page without changing scrollY.
    app.executeActiveTabJs("const bounceBand = document.createElement('div');"
                           "bounceBand.style.cssText='position:fixed;top:66px;left:25%;width:50%;height:104px;background:#4285f4';"
                           "document.body.appendChild(bounceBand);window.scrollTo(0,4000);"
                           "requestAnimationFrame(()=>requestAnimationFrame(()=>document.title='Bounce ready'));");
    if (!until([&] { return bar.tabs[0].title == "Bounce ready"; })) return fail("Bottom stretch setup failed");
    wheel(ScrollPhase::MayBegin, 0);
    if (!until([&] { return hasBlueRow(int(2 * (800 - gesturePageTop)), 220); }))
        return fail("Blue band did not reach the live viewport");
    wheel(ScrollPhase::Began, -80);
    wheel(ScrollPhase::Changed, -200);
    const auto bounceFrame = draw();
    if (pageOffset() >= -gesturePageTop || !std::any_of(bounceFrame.images.begin(), bounceFrame.images.end(),
        [&](const auto& image) {
            return image.image.width() == 2400 && image.image.height() == int(2 * (800 - gesturePageTop)) &&
                   image.frame.y < 0 && image.style.clipRect.y == 0 && image.style.clipRect.w == 800;
        })) return fail("Bottom stretch clipped live content at the tab track");
#ifdef __APPLE__
    const auto bounceCapture = page.parent_path() / "toolbar-bounce.png";
    if (!renderer.captureNextFrameToPNG(bounceCapture.string()) || !renderer.renderImmediate(bounceFrame, true))
        return fail("Could not render the bottom stretch");
    const auto bounceImage = loadImageFile(bounceCapture);
    if (!bounceImage) return fail("Could not read the bottom stretch");
    auto bandContrast = [&](int y) {
        const auto pixels = bounceImage.pixels();
        const int width = bounceImage.width();
        const int row = y * bounceImage.height() / 800;
        int peak = 0;
        for (int x = width / 3; x < width * 2 / 3; ++x) {
            const size_t i = (size_t(row) * width + x) * 4;
            peak = std::max(peak, int(pixels[i + 2]) - int(pixels[i]));
        }
        return peak;
    };
    if (bandContrast(4) < 80 || bandContrast(15) < 25)
        return fail("Bottom stretch lost the page color above or inside the tab track");
#endif
    wheel(ScrollPhase::Ended, 0);
    if (!until([&] { return std::abs(pageOffset()) < .01f; })) return fail("Compact bottom stretch did not settle");
    app.executeActiveTabJs("bounceBand.remove();");
    // At the document origin, the toolbar samples across the whole width.
    // Keep the light stripe
    // distinct from the white canvas so the pull test detects a lost fill.
    app.executeActiveTabJs("const pullFixture = document.createElement('div'); pullFixture.id = 'pullFixture';"
                           "pullFixture.style.cssText='position:fixed;right:18px;top:30px;width:85px;height:40px;"
                           "border-radius:20px;background:#1a73e8'; document.body.appendChild(pullFixture);"
                           "const stripeFixture=document.createElement('div'); stripeFixture.id='stripeFixture';"
                           "stripeFixture.style.cssText='position:fixed;z-index:9999;top:0;left:0;right:0;height:12px;background:linear-gradient(90deg,#ddd 0%,#ddd 25%,#333 25%,#333 50%,#ddd 50%)';"
                           "document.body.appendChild(stripeFixture);"
                           "window.scrollTo(0,0); requestAnimationFrame(()=>requestAnimationFrame(()=>document.title='At top'));");
    if (!until([&] { return bar.tabs[0].title == "At top"; })) return fail("Pull-to-refresh setup failed");
    wheel(ScrollPhase::MayBegin, 0);
    for (int i = 0; i < 12; ++i) { app.tick(1.f/120); std::this_thread::sleep_for(std::chrono::milliseconds(8)); }
    // The renderer can report the title before the corresponding CEF paint.
    // Check the centers of the light and dark bands, away from antialiased edges.
    int lightSample = -1, darkSample = -1;
    if (!until([&] {
        const auto frame = draw();
        for (const auto& image : frame.images) {
            if (image.image.width() != 2400 || image.image.height() != int(2 * (800 - gesturePageTop))) continue;
            const auto pixels = image.image.pixels();
            const size_t row = 8 * 2400 * 4;
            if (pixels.size() <= row + 900 * 4) continue;
            darkSample = pixels[row + 900 * 4];
            lightSample = pixels[row + 300 * 4];
            if (darkSample < 100 && lightSample > 200) return true;
        }
        return false;
    })) {
        std::cerr << "Toolbar band samples " << lightSample << ", " << darkSample << '\n';
        return fail("Timed out waiting for the striped toolbar fixture to paint");
    }
    // The same fill must reach from the top of the window to the first
    // live document pixel, including every fractional position on recoil.
    auto chromeColor = [&](const DrawList& frame) -> Vec4 {
        for (const auto& image : frame.images) {
            if (image.image.width() != 2400 || image.image.height() != int(2 * (800 - gesturePageTop))) continue;
            for (const auto& rect : frame.backdropRects)
                if (rect.x == 0.f && rect.y == 0.f && rect.w == 1200.f &&
                    std::abs(rect.h - image.frame.y) < .01f) return rect.fillColor;
        }
        return {};
    };
    // The first paint starts the transition. Wait for the width-weighted
    // color of the three light quarters and one dark quarter at the origin.
    if (!until([&] {
        const auto top = chromeColor(draw());
        const float gray = (3 * lightSample + darkSample) / (4.f * 255.f);
        return std::abs(top.x - gray) + std::abs(top.y - gray) + std::abs(top.z - gray) < .0005f;
    })) {
        const auto top = chromeColor(draw());
        std::cerr << "Rest color " << top.x << ", " << top.y << ", " << top.z
                  << " from bands " << lightSample << ", " << darkSample << '\n';
        return fail("Toolbar did not settle on the striped header color");
    }
    const auto restFrame = draw();
    const auto actionCenter = bar.actionGroup().frame.center();
    auto actionGlass = [&](const DrawList& frame) -> const GlassCmdGPU* {
        for (const auto& glass : frame.glassMain)
            if (glass.refractionHeight > .5f && glass.shapeCount == 1 &&
                std::abs(glass.shapes[0].cx - actionCenter.x) < .1f &&
                std::abs(glass.shapes[0].cy - actionCenter.y) < .1f)
                return &glass;
        return nullptr;
    };
    const auto* restingGlass = actionGlass(restFrame);
    if (!restingGlass) return fail("Right toolbar glass missing at rest");
    auto stableActionGlass = [&](const DrawList& frame) {
        const auto* glass = actionGlass(frame);
        return glass && glass->shapes[0].hx == restingGlass->shapes[0].hx &&
               glass->shapes[0].hy == restingGlass->shapes[0].hy &&
               glass->shapes[0].scale == restingGlass->shapes[0].scale &&
               glass->shadowAlpha == restingGlass->shadowAlpha &&
               glass->shadowBlur == restingGlass->shadowBlur &&
               glass->shadowOffsetY == restingGlass->shadowOffsetY;
    };
#ifdef __APPLE__
    // Inspect the actual rendered right toolbar during the same pull as the
    // page content translates, including the outside shadow of the group.
    const auto pullCapture = page.parent_path() / "pull-toolbar.png";
    auto captureToolbar = [&](const DrawList& frame) -> Image {
        if (!renderer.captureNextFrameToPNG(pullCapture.string()) || !renderer.renderImmediate(frame, true)) return {};
        return loadImageFile(pullCapture);
    };
    const auto restToolbar = captureToolbar(restFrame);
    if (!restToolbar) return fail("Could not capture toolbar at rest");
#endif
    wheel(ScrollPhase::Began, 30);
    wheel(ScrollPhase::Changed, 30);
    if (pageOffset() <= 5 || pageOffset() >= 104) return fail("Pull-to-refresh lost ownership of the top edge");
    auto hasStretchedTopRow = [](const DrawList& frame) {
        return std::any_of(frame.images.begin(), frame.images.end(), [](const auto& image) {
            return image.frame.y == 0.f && image.style.source.h > 0.f && image.style.source.h <= 2.f;
        });
    };
    auto difference = [](Vec4 a, Vec4 b) {
        return std::abs(a.x - b.x) + std::abs(a.y - b.y) + std::abs(a.z - b.z);
    };
    const auto pulledFrame = draw();
    const Vec4 restingColor = chromeColor(restFrame);
    const Vec4 revealedColor = chromeColor(pulledFrame);
    if (hasStretchedTopRow(restFrame) || hasStretchedTopRow(pulledFrame) ||
        restingColor.w != 1.f || revealedColor.w != 1.f || !stableActionGlass(pulledFrame))
        return fail("Toolbar must use a solid sampled edge color without stretching page pixels");
    auto isReveal = [&](const UIRectCmdGPU& rect) {
        return rect.x == 0.f && rect.y == gesturePageTop && rect.w == 1200.f && rect.h > 0.f && rect.h < 104.f;
    };
    auto hasSplitReveal = [&](const DrawList& frame) {
        // The spinner gap is painted in the optical backdrop. It must match
        // the sampled color and must never cover the glass in the foreground.
        const auto color = chromeColor(frame);
        return std::any_of(frame.backdropRects.begin(), frame.backdropRects.end(), [&](const auto& rect) {
                   return isReveal(rect) && (rect.fillColor.w != 1.f || difference(rect.fillColor, color) > .001f);
               }) ||
               std::any_of(frame.uiMainRects.begin(), frame.uiMainRects.end(), isReveal);
    };
    const auto pageBackground = std::find_if(pulledFrame.backdropRects.begin(), pulledFrame.backdropRects.end(),
        [](const UIRectCmdGPU& rect) {
            return rect.x == 0.f && rect.y == 0.f && rect.w == 1200.f && rect.h == 800.f;
        });
    if (pageBackground == pulledFrame.backdropRects.end() || hasSplitReveal(pulledFrame) ||
        difference(revealedColor, restingColor) > .001f)
        return fail("Top pull did not preserve the resting toolbar color cleanly");
    const float pulledOffset = pageOffset();
#ifdef __APPLE__
    const auto pulledToolbar = captureToolbar(pulledFrame);
    if (!pulledToolbar || pulledToolbar.width() != restToolbar.width() || pulledToolbar.height() != restToolbar.height())
        return fail("Could not capture toolbar during pull");
    const auto toolbarRegion = bar.actionGroup().frame.inset(-12.f);
    auto toolbarDifference = [&](const Image& frame) {
        if (!frame || frame.width() != restToolbar.width() || frame.height() != restToolbar.height()) return 255.0;
        const auto a = restToolbar.pixels(), b = frame.pixels();
        const int width = restToolbar.width(), height = restToolbar.height();
        const int x0 = std::max(0, int(toolbarRegion.x * width / 1200));
        const int x1 = std::min(width, int(toolbarRegion.right() * width / 1200));
        const int y0 = std::max(0, int(toolbarRegion.y * height / 800));
        const int y1 = std::min(height, int(toolbarRegion.bottom() * height / 800));
        double sum = 0;
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
                for (int channel = 0; channel < 3; ++channel) {
                    const auto index = (size_t(y) * width + x) * 4 + channel;
                    sum += std::abs(int(a[index]) - int(b[index]));
                }
        return sum / std::max(1, (x1 - x0) * (y1 - y0) * 3);
    };
    // Reproduce the former bug in a separate draw list: the opaque reveal
    // covers the glass as a foreground rectangle. The real Metal output
    // must retain the reflection in the band below the chrome boundary.
    auto clippedFrame = pulledFrame;
    auto cover = *pageBackground;
    cover.y = gesturePageTop;
    cover.h = pulledOffset;
    clippedFrame.uiMainRects.push_back(cover);
    const auto clippedToolbar = captureToolbar(clippedFrame);
    if (!clippedToolbar || clippedToolbar.width() != pulledToolbar.width() ||
        clippedToolbar.height() != pulledToolbar.height()) return fail("Could not capture the clipped-reflection fixture");
    const auto goodPixels = pulledToolbar.pixels(), clippedPixels = clippedToolbar.pixels();
    double reflectionDifference = 0;
    size_t reflectionSamples = 0;
    const int width = pulledToolbar.width(), height = pulledToolbar.height();
    const int x0 = int(bar.actionGroup().frame.x * width / 1200);
    const int x1 = std::min(width, int(bar.actionGroup().frame.right() * width / 1200));
    const int y0 = int(gesturePageTop * height / 800);
    const int y1 = std::min(height, int((gesturePageTop + 8.f) * height / 800));
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x)
            for (int channel = 0; channel < 3; ++channel) {
                const auto index = (size_t(y) * width + x) * 4 + channel;
                reflectionDifference += std::abs(int(goodPixels[index]) - int(clippedPixels[index]));
                ++reflectionSamples;
            }
    if (!reflectionSamples || reflectionDifference / reflectionSamples < .5)
        return fail("Metal output did not preserve the reflection under the toolbar during the reveal");
    std::cout << "Preserved reflection band pixel difference: " << reflectionDifference / reflectionSamples << '\n';
#endif
    if (difference(restingColor, pageBackground->fillColor) <= .001f)
        return fail("Striped edge fixture must differ from the page background");
    float previousDistance = difference(revealedColor, restingColor);
    wheel(ScrollPhase::Ended, 0);
    bool sawIntermediateOffset = false;
    bool recoilStable = true;
    if (!until([&] {
        const auto frame = draw();
        const auto color = chromeColor(frame);
        const auto distance = difference(color, restingColor);
        const auto offset = pageOffset();
        recoilStable &= stableActionGlass(frame) && !hasStretchedTopRow(frame) &&
            color.w == 1.f && distance <= previousDistance + .001f && !hasSplitReveal(frame);
        previousDistance = distance;
        if (offset > .05f && offset < pulledOffset - .05f && !sawIntermediateOffset) {
            sawIntermediateOffset = true;
#ifdef __APPLE__
            if (!captureToolbar(frame)) recoilStable = false;
#endif
        }
        return std::abs(offset) < .01f;
    }) || !bar.editing() || !sawIntermediateOffset || !recoilStable ||
        difference(chromeColor(draw()), restingColor) > .001f)
        return fail("Focused top pull did not preserve the toolbar's sampled color");
#ifdef __APPLE__
    if (toolbarDifference(captureToolbar(draw())) > 1.0)
        return fail("Right toolbar did not return to its resting material after recoil");
#endif
    // Offscreen tabs have no native backdrop. Reversals and jumps must
    // never submit saved document rows to either toolbar material.
    app.executeActiveTabJs("pullFixture.remove(); stripeFixture.style.cssText="
                           "'position:absolute;top:364px;left:0;right:0;height:20px;background:#4285f4';");
    auto scrollAndPaint = [&](int y) {
        const auto marker = "Scrolled " + std::to_string(y);
        app.executeActiveTabJs("window.scrollTo(0," + std::to_string(y) + ");"
            "requestAnimationFrame(()=>requestAnimationFrame(()=>document.title='Scrolled '+window.scrollY))");
        return until([&] {
            draw();
            return bar.tabs[0].title == marker;
        });
    };
    for (bool liquid : {true, false}) {
        preferences.refractiveGlassToolbar = liquid;
        app.setViewport(1200, 800);
        gesturePageTop = Metrics::kToolbarHeight - (liquid ? toolbarGlassUnderlap : 0.f);
        if (!until([&] { return frameIs(1200, int(800 - gesturePageTop)); }))
            return fail("Offscreen viewport failed to resize");
        for (int y : {300, 398, 510, 2798, 398, 380, 398, 0}) {
            if (!scrollAndPaint(y)) return fail("Offscreen scroll failed to settle");
            for (const auto& item : draw().images)
                if (item.style.layer == ImageLayer::Backdrop && item.frame.w >= 1199 &&
                    item.frame.y < gesturePageTop && item.frame.h <= Metrics::kToolbarHeight)
                    return fail("Offscreen toolbar replayed document rows");
        }
    }
    // A fixed banner stays in the viewport while a full-width band scrolls below
    // it. Its button must not leave a second copy behind the toolbar controls.
    app.executeActiveTabJs("window.scrollTo(0,0);"
                           "stripeFixture.style.cssText='position:absolute;top:180px;left:0;right:0;height:48px;background:#4285f4';"
                           "const fixedBanner=document.createElement('div');"
                           "fixedBanner.style.cssText='position:fixed;inset:0 0 auto;height:74px;background:#eee;z-index:9999';"
                           "fixedBanner.innerHTML='<div style=\"position:absolute;right:60px;top:12px;width:96px;"
                           "height:32px;border-radius:6px;background:#135bda;color:white;text-align:center;line-height:32px\">Continue</div>';"
                           "document.body.append(fixedBanner);");
    for (bool liquid : {true, false}) {
        preferences.refractiveGlassToolbar = liquid;
        app.setViewport(1200, 800);
        const int bannerDepth = int(2 * (Metrics::kToolbarHeight - (liquid ? toolbarGlassUnderlap : 0.f)));
        const int pageHeight = 1600 - bannerDepth;
        app.executeActiveTabJs("window.scrollTo(0,0);");
        if (!until([&] { return hasBlueRow(pageHeight, 400) && hasBlueRow(pageHeight, 36, 2140); }))
            return fail("Fixed banner did not paint above the scrolling band");
        app.executeActiveTabJs("window.scrollTo(0,44);");
        if (!until([&] { return hasBlueRow(pageHeight, 300) && hasBlueRow(pageHeight, 36, 2140); }))
            return fail("Page did not scroll beneath the fixed banner");
        const auto bannerFrame = draw();
        if (const char* path = std::getenv(liquid ? "SAFARIUM_BANNER_CAPTURE" : "SAFARIUM_DEFAULT_BANNER_CAPTURE")) {
            renderer.captureNextFrameToPNG(path);
            renderer.renderImmediate(bannerFrame, true);
        }
#ifdef __APPLE__
        if (liquid) {
            const auto cap = captureToolbar(bannerFrame);
            if (!cap) return fail("Could not capture fixed-banner glass toolbar");
            const auto px = cap.pixels();
            const int cw = cap.width(), ch = cap.height();
            const int probeX = std::clamp((2140 * cw) / 2400, 0, cw - 1);
            for (int row = 2; row < std::min(ch, 80); ++row) {
                const auto i = (size_t(row) * size_t(cw) + size_t(probeX)) * 4u;
                if (int(px[i + 2]) - int(px[i]) > 35)
                    return fail("Fixed banner button leaked into rendered Liquid Glass toolbar");
            }
        }
#endif
    }
    app.executeActiveTabJs("fixedBanner.remove();");
    app.executeActiveTabJs("window.scrollTo(0,0);");
    auto escapeAddress = InputEvent::signal(InputEvent::KeyDown);
    escapeAddress.keyCode = KeyCode::Escape;
    app.onInput(escapeAddress);
    // At rest a colored header can sit on an unrelated white canvas.
    // A single tint should ignore the search field below the edge.
    app.executeActiveTabJs("stripeFixture.style.cssText='position:absolute;top:0;left:0;right:0;"
                           "height:60px;background:linear-gradient(90deg,#253b82,#207a48)';"
                           "stripeFixture.innerHTML='<div style=\"position:absolute;inset:8px 20%;background:white\"></div>';");
    for (bool liquid : {true, false}) {
        preferences.refractiveGlassToolbar = liquid;
        gesturePageTop = Metrics::kToolbarHeight - (liquid ? toolbarGlassUnderlap : 0.f);
        app.setViewport(1200, 800);
        const int pageHeight = int(2 * (800 - gesturePageTop));
        if (!until([&] {
            for (const auto& call : draw().images) {
                if (call.image.width() != 2400 || call.image.height() != pageHeight) continue;
                const auto px = call.image.pixels();
                return px[4 * 2100 + 1] > 100 && px[(2400 * 40 + 1200) * 4] > 240;
            }
            return false;
        })) return fail("Gradient navigation fixture did not paint");
        if (!until([&] { return chromeColor(draw()).x < .3f; }))
            return fail("A colorful header picked up the white page or its search field");
    }
    app.executeActiveTabJs("stripeFixture.replaceChildren();");
    // A contrasting navigation bar moves with the document. Pull, reverse
    // without lifting, then release. The exposed canvas must meet the glass
    // continuously, and the color at a given offset must be reversible.
    app.executeActiveTabJs("stripeFixture.style.cssText='position:absolute;top:0;left:0;right:0;"
                           "height:40px;background:#3157bb';");
    for (bool liquid : {true, false}) {
        preferences.refractiveGlassToolbar = liquid;
        app.setViewport(1200, 800);
        gesturePageTop = Metrics::kToolbarHeight - (liquid ? toolbarGlassUnderlap : 0.f);
        if (!until([&] { return hasBlueRow(int(2 * (800 - gesturePageTop)), 12); }))
            return fail("Top navigation did not paint");
        const auto headerColor = chromeColor(draw());
        wheel(ScrollPhase::MayBegin, 0);
        wheel(ScrollPhase::Began, 12);
        const auto midway = chromeColor(draw());
        wheel(ScrollPhase::Changed, 48);
        const auto held = draw();
        const auto pulled = chromeColor(held);
        if (hasSplitReveal(held) || pulled.w != 1 || midway.w != 1 ||
            std::abs(pageOffset() - 60.f) > .01f ||
            difference(midway, headerColor) > .001f || difference(pulled, headerColor) > .001f)
            return fail("Top pull did not preserve the navigation toolbar color");
#ifdef __APPLE__
        if (liquid) {
            const auto image = captureToolbar(held);
            if (!image) return fail("Could not capture the top rubber band");
            // Outside the tab track, the old split was inside the lens,
            // eight points above the actual scroll-edge fade.
            const int row = int(gesturePageTop * image.height() / 800);
            const int x = 920 * image.width() / 1200;
            const auto pixels = image.pixels();
            for (int c = 0; c < 3; ++c) {
                const auto i = (size_t(row) * image.width() + x) * 4 + c;
                if (std::abs(int(pixels[i - 3 * image.width() * 4]) - pixels[i + 3 * image.width() * 4]) > 3)
                    return fail("Metal showed a hard line inside the glass during top pull");
            }
        }
#endif
        wheel(ScrollPhase::Changed, -48);
        if (difference(chromeColor(draw()), midway) > .001f)
            return fail("Top pull changed color on direction reversal");
        wheel(ScrollPhase::Ended, 0);
        if (!until([&] { return std::abs(pageOffset()) < .01f; }) ||
            difference(chromeColor(draw()), headerColor) > .001f)
            return fail("Releasing the top pull left a stale canvas color");
    }
    preferences.refractiveGlassToolbar = originalGlass;
    app.executeActiveTabJs("document.body.style.background='';");
    app.executeActiveTabJs("document.getElementById('pullFixture')?.remove(); document.getElementById('stripeFixture')?.remove(); document.body.style.minHeight='';");
    preferences.showFavoritesBar = true;
    app.setViewport(1200, 800);
    if (!until([&] { return frameIs(1200, 720); })) return fail("Could not restore favorites after the pull fixture");
    // The clip moves each frame, but the live document should only see the endpoints.
    auto slideSidebar = [&](bool open, int frames) {
        app.setSidebarOpen(open);
        float previous = bar.sidebarInset;
        for (int i = 0; i < frames; ++i) {
            app.tick(1.f / 60);
            const auto frame = draw();
            if (open ? bar.sidebarInset < previous : bar.sidebarInset > previous) return false;
            previous = bar.sidebarInset;
            const auto page = std::find_if(frame.images.begin(), frame.images.end(), [](const auto& image) {
                return image.image.height() == 1440 && image.image.width() >= 1920;
            });
            if (page == frame.images.end() || page->frame.w != page->image.width() * .5f ||
                std::abs(page->frame.x - bar.sidebarInset) > .5f ||
                std::abs(page->style.clipRect.z + page->frame.x - 1200) > .5f) return false;
            if (page->frame.w != 1200 && !(page->frame.w == 960 && (!open || i >= 20))) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return true;
    };
    if (!slideSidebar(true, 23) || !until([&] { return frameIs(960, 720); }))
        return fail("Opening sidebar resized the live page during the slide");
    if (!slideSidebar(false, 23) || !until([&] { return frameIs(1200, 720); }))
        return fail("Closing sidebar submitted intermediate page widths");
    if (!slideSidebar(true, 7) || !slideSidebar(false, 23) || !frameIs(1200, 720))
        return fail("Reversing sidebar disturbed the full-width page");
    app.setSidebarOpen(true, true);
    if (!until([&] { return frameIs(960, 720); })) return fail("Sidebar and favorites must compose");
    hit(262, 66);
    if (!bar.tabs[0].address.empty() || !bar.canGoBack) return fail("Grid did not navigate to Start Page");
    key('f');
    if (app.isFindBarOpen()) return fail("Find is unavailable on Start Page");
    key('d');
    key('d', true);
    if (app.bookmarksStore().all().size() != 20) return fail("Native pages must not be saved");
    app.executeActiveTabJs("document.title = 'Page behind grid'; location.hash = 'behind'");
    // Give the renderer time to deliver both callbacks while the native page is showing.
    for (int i = 0; i < 30; ++i) {
        app.tick(.01f);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (bar.tabs[0].title != "Start Page" || !bar.tabs[0].address.empty())
        return fail("Hidden page changed the Start Page");
    key('[');
    if (bar.tabs[0].address != "file://" + page.string() + "#behind" ||
        bar.tabs[0].title != "Page behind grid") return fail("Back did not restore the live title and address");
    app.executeActiveTabJs("document.title = window.liveMarker === 7 ? 'Returned' : 'Lost'");
    if (!until([&] { return bar.tabs[0].title == "Returned"; })) return fail("Back lost the live document");
    app.setSidebarOpen(false, true);
    draw();
    hit(55, 66, true);
    if (bar.tabs.size() != 3 || bar.selected != 2 || !bar.tabs[2].address.ends_with("#0"))
        return fail("Modified favorite click must open a selected tab");
    if (!until([&] { return bar.tabs[2].title == "Loaded" && !app.isActiveWebLoading() && frameIs(1200,720); }))
        return fail("Favorite did not paint");
    app.executeActiveTabJs("window.onhashchange = () => document.title = location.hash; document.title = 'Ready'");
    if (!until([&] { return bar.tabs[2].title == "Ready"; })) return fail("Missing hash listener");
    draw();
    hit(1184, 66);
    special(KeyCode::DownArrow);
    special(KeyCode::Return);
    if (!bar.tabs[2].address.ends_with("#" + std::to_string(visible)) || bar.tabs.size() != 3)
        return fail("Overflow menu did not open the first hidden item in place");
    if (!until([&] { return !app.isActiveWebLoading() && bar.canGoBack &&
                            bar.tabs[2].title == "#" + std::to_string(visible); }))
        return fail("Overflow navigation failed");
    auto previewSwipe = [&](float dx) {
        auto event = InputEvent::signal(InputEvent::Swipe);
        event.x = 600;
        event.y = 400;
        event.dx = dx;
        event.precise = true;
        event.phase = ScrollPhase::Began;
        app.onInput(event);
        const auto frame = draw();
        event.phase = ScrollPhase::Cancelled;
        app.onInput(event);
        for (int i = 0; i < 36; ++i) app.tick(1.f / 60);
        return std::count_if(frame.images.begin(), frame.images.end(), [](const auto& image) {
            return image.style.layer == ImageLayer::Backdrop && image.frame.w > 900 && image.frame.h > 500 &&
                   image.style.clipRect.z > 0;
        }) == 2;
    };
    if (!previewSwipe(340)) return fail("Back swipe lost the previous document image");
    key('[');
    if (!until([&] { return bar.tabs[2].title == "#0" && bar.tabs[2].address.ends_with("#0") && bar.canGoForward; }))
        return fail("Back did not reach the first favorite");
    if (!previewSwipe(-340)) return fail("Forward swipe lost the next document image");
    key('[');
    if (!bar.tabs[2].address.empty()) return fail("Duplicate browser history entry before Start Page");
    key(']');
    if (!bar.tabs[2].address.ends_with("#0")) return fail("Forward lost the live favorite");
    key(']');
    if (!until([&] { return bar.tabs[2].address.ends_with("#" + std::to_string(visible)); }))
        return fail("Forward did not reach overflow favorite");
    app.executeActiveTabJs("location.hash = 'menu-third'");
    if (!until([&] { return bar.tabs[2].address.ends_with("#menu-third") && bar.tabs[2].title == "#menu-third"; }))
        return fail("History menu fixture did not navigate");
    auto navMenu = [&](int direction, bool hold) {
        draw(); // Recompute navigation button geometry for the new history state.
        auto p = bar.navigationGroup().cell(direction).center();
        auto event = InputEvent::signal(hold ? InputEvent::MouseDown : InputEvent::ContextMenu);
        event.x = p.x; event.y = p.y;
        event.alt = !hold;
        app.onInput(event);
        if (hold) {
            for (int i = 0; i < 36; ++i) app.tick(1.f / 60);
            event.type = InputEvent::MouseUp;
            app.onInput(event);
        }
        return bar.menuOpen();
    };
    // Let the asynchronous Chromium navigation list reach the toolbar.
    std::vector<ContextMenu::Item> historyItems;
    if (!until([&] { historyItems.clear(); bar.prepareHistoryMenu(false, false, historyItems); return historyItems.size() >= 3; })) {
        std::cerr << "Back history item count " << historyItems.size() << '\n';
        return fail("Chromium navigation list did not arrive");
    }
    if (!navMenu(0, false)) return fail("Right-click Back did not open session history");
    special(KeyCode::Home); special(KeyCode::DownArrow); special(KeyCode::Return);
    if (!until([&] { return bar.tabs[2].address.ends_with("#0") && bar.canGoForward; }))
        { std::cerr << "Back menu result suffix: " << bar.tabs[2].address.substr(bar.tabs[2].address.find('#') == std::string::npos ? bar.tabs[2].address.size() : bar.tabs[2].address.find('#')) << '\n';
          return fail("Back history menu did not jump two entries"); }
    for (int i = 0; i < 20; ++i) { app.tick(1.f / 60); std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    if (!navMenu(1, true)) return fail("Holding Forward did not open session history");
    special(KeyCode::DownArrow); special(KeyCode::DownArrow); special(KeyCode::Return);
    if (!until([&] { return bar.tabs[2].address.ends_with("#menu-third"); }))
        return fail("Forward history menu did not jump two entries");
    key('b', true);
    if (bar.favoritesBarVisible || BrowserSettingsStore().data().showFavoritesBar)
        return fail("Hiding Favorites was not persisted");
    auto has = [](const DrawList& list, const std::string& text) {
        return std::any_of(list.texts.begin(), list.texts.end(), [&](const auto& t) { return t.text == text; });
    };
    auto pointer = [&](InputEvent::Type event, float x, float y, bool alt = false) {
        auto e = InputEvent::signal(event);
        e.x = x; e.y = y; e.alt = alt;
        app.onInput(e);
    };
    const auto missing = page.parent_path() / "retry.html";
    const auto retryUrl = "file://" + missing.string();
    app.navigateActiveTab(retryUrl);
    if (!until([&] { return has(draw(), "Safarium Can’t Open the Page"); }) ||
        bar.tabs[bar.selected].address != retryUrl)
        return fail("Missing local document should present the native load error and keep its URL");
    std::ofstream(missing) << "<title>Retry succeeded</title>";
    key('r');
    if (!until([&] { return bar.tabs[bar.selected].title == "Retry succeeded" &&
        !has(draw(), "Safarium Can’t Open the Page"); })) return fail("Page error did not clear after a successful retry");
    app.executeActiveTabJs(
        "window.pointerEvents = 0;"
        "addEventListener('mousemove', () => ++window.pointerEvents);"
        "addEventListener('contextmenu', e => { e.preventDefault(); ++window.pointerEvents; });"
        "document.title = 'Pointer fixture ready';");
    if (!until([&] { return bar.tabs[bar.selected].title == "Pointer fixture ready"; }))
        return fail("Web pointer fixture did not start");
    const auto downloadsAnchor = bar.downloadButton().center();
    hit(downloadsAnchor.x, downloadsAnchor.y);
    if (!bar.downloads.isOpen()) return fail("Downloads fixture did not open");
    pointer(InputEvent::MouseMove, 400, 420);
    pointer(InputEvent::ContextMenu, 400, 420);
    if (bar.downloads.isOpen()) return fail("Right-click outside Downloads did not dismiss it");
    app.executeActiveTabJs("document.title = 'Pointer events ' + window.pointerEvents");
    if (!until([&] { return bar.tabs[bar.selected].title.starts_with("Pointer events "); }) ||
        bar.tabs[bar.selected].title != "Pointer events 0")
        return fail("Downloads popover leaked hover or context menu events to CEF");
    // The settings popover is opened over the already-loaded local fixture;
    // supplying a host in the toolbar does not navigate to an external site.
    const auto originalAddress = bar.tabs[bar.selected].address;
    bar.tabs[bar.selected].address = "https://popover.example.test/";
    const auto settingsTitle = "When visiting popover.example.test:";
    app.executeActiveTabJs(
        "window.pointerEvents = 0;"
        "addEventListener('mousedown', () => ++window.pointerEvents);"
        "addEventListener('mouseup', () => ++window.pointerEvents);"
        "addEventListener('wheel', () => ++window.pointerEvents);");
    auto settlePopover = [&] { for (int i = 0; i < 90; ++i) app.tick(1.f / 60); };
    auto toolbarTab = bar.tabRect(bar.selected);
    const Vec2 pageMenuPoint{bar.tabLayout == "compact" ? toolbarTab.right() - 20.f : toolbarTab.x + 20.f, toolbarTab.center().y};
    app.setWebsiteSettingsOpen(true, true);
    if (!has(draw(), settingsTitle)) return fail("Website Settings fixture did not open");
    hit(pageMenuPoint.x, pageMenuPoint.y);
    settlePopover();
    if (bar.menuOpen() || has(draw(), settingsTitle)) return fail("Outside click on Page Menu did not dismiss and consume Website Settings");
    for (auto press : {InputEvent::MouseDown, InputEvent::ContextMenu, InputEvent::MiddleMouseDown}) {
        app.setWebsiteSettingsOpen(true, true);
        const auto frame = draw();
        if (!has(frame, settingsTitle)) return fail("Website Settings did not reopen");
        const Vec2 inside{toolbarTab.center().x, toolbarTab.bottom() + 85.f};
        pointer(InputEvent::MouseMove, inside.x, inside.y);
        pointer(InputEvent::Scroll, inside.x, inside.y);
        pointer(press, 400, 425);
        if (press == InputEvent::MouseDown) pointer(InputEvent::MouseUp, 400, 425);
        if (press == InputEvent::MiddleMouseDown) pointer(InputEvent::MiddleMouseUp, 400, 425);
        settlePopover();
        if (has(draw(), settingsTitle)) return fail("Outside pointer press did not close Website Settings");
    }
    app.setWebsiteSettingsOpen(true, true);
    special(KeyCode::Escape);
    settlePopover();
    if (has(draw(), settingsTitle)) return fail("Escape did not close Website Settings");
    app.executeActiveTabJs("document.title = 'Popover events ' + window.pointerEvents");
    if (!until([&] { return bar.tabs[bar.selected].title.starts_with("Popover events "); }) ||
        bar.tabs[bar.selected].title != "Popover events 0")
        return fail("Website Settings leaked a pointer or scroll event to the page");
    bar.tabs[bar.selected].address = originalAddress;
    app.executeActiveTabJs(
        "addEventListener('mousedown', e => { if (e.button === 2) document.title = 'Web right click received'; });"
        "document.title = 'Plain pointer fixture ready';");
    if (!until([&] { return bar.tabs[bar.selected].title == "Plain pointer fixture ready"; }))
        return fail("Plain pointer fixture did not start");
    pointer(InputEvent::ContextMenu, 410, 425);
    if (!until([&] { return bar.tabs[bar.selected].title == "Web right click received"; }))
        return fail("Right-click on unobstructed web content no longer reaches CEF");

    app.navigateActiveTab("");
    auto start = draw();
    if (!has(start, "Recently Viewed") || !has(start, "Show All") ||
        !has(start, "No trackers prevented in the last 30 days")) return fail("Empty standard Start Page sections");
    {
        ClosedTab closed;
        closed.title = "Closed document";
        closed.address = "https://example.test/document";
        bar.recentlyClosed.insert(bar.recentlyClosed.begin(), closed);
        const auto page = draw();
        bar.recentlyClosed.erase(bar.recentlyClosed.begin());
        for (const char* label : {"Edit", "Closed document"}) {
            const auto text = std::find_if(page.texts.begin(), page.texts.end(),
                [&](const auto& call) { return call.text == label; });
            if (text == page.texts.end()) return fail("Missing Start Page action");
            for (auto* layer : {&page.glassOverlay, &page.glassMain}) {
                for (const auto& glass : *layer) {
                    const auto& r = glass.shapes[0];
                    if (std::abs(r.cx - text->x) < r.hx && std::abs(r.cy - text->y) < r.hy)
                        return fail("Start Page label covered by glass");
                }
            }
        }
    }
    auto editContentAnimating = [&] {
        for (int i = 0; i < 90; ++i) {
            app.tick(1.f/120);
            const auto frame = draw();
            const auto heading = std::find_if(frame.texts.begin(), frame.texts.end(), [](const auto& text) {
                return text.text == "Drag to Reorder" && text.drawScale > .02f && text.drawScale < .85f;
            });
            if (heading == frame.texts.end()) continue;
            return std::any_of(frame.texts.begin(), frame.texts.end(), [&](const auto& text) {
                return text.text == "Background Image" && std::abs(text.drawScale - heading->drawScale) < .001f;
            });
        }
        return false;
    };
    app.setEditPopoverOpen(true);
    if (!editContentAnimating()) return fail("Start Page Edit controls did not animate with its opening glass");
    settlePopover();
    app.setEditPopoverOpen(false);
    if (!editContentAnimating()) return fail("Start Page Edit controls disappeared before its closing glass");
    settlePopover();
    for (auto press : {InputEvent::MouseDown, InputEvent::ContextMenu, InputEvent::MiddleMouseDown}) {
        app.setEditPopoverOpen(true, true);
        if (!has(draw(), "Drag to Reorder")) return fail("Start Page Edit fixture did not open");
        const auto toolbarPoint = bar.downloadButton().center();
        pointer(press, toolbarPoint.x, toolbarPoint.y);
        if (press == InputEvent::MouseDown) pointer(InputEvent::MouseUp, toolbarPoint.x, toolbarPoint.y);
        if (press == InputEvent::MiddleMouseDown) pointer(InputEvent::MiddleMouseUp, toolbarPoint.x, toolbarPoint.y);
        settlePopover();
        if (bar.downloads.isOpen() || has(draw(), "Drag to Reorder")) return fail("Start Page Edit outside click leaked to the toolbar");
    }
    {
        SafariumApp privateWindow(true);
        privateWindow.setViewport(1200, 800);
        privateWindow.setEditPopoverOpen(true, true);
        DrawList priv;
        privateWindow.buildDrawList(priv, renderer);
        if (!has(priv, "Private Browsing") || has(priv, "Recently Viewed") || has(priv, "Privacy Report") ||
            has(priv, "Reading List") || has(priv, "Suggestions") || has(priv, "Frequently Visited") ||
            !has(priv, "Background Image")) return fail("Private Start Page and Edit controls leaked regular sections");
        auto& auth = privateWindow.authentication.emplace();
        auto& authCompletion = auth.password;
        privateWindow.toolbar().tabs[0].title="Private fixture page";
        bool synchronousLockedFrame=false;
        privateWindow.onFrame = [&](FrameSubmissionOptions options) {
            DrawList submitted;
            privateWindow.buildDrawList(submitted,renderer);
            synchronousLockedFrame=options.waitForCompletion&&privateWindow.isPrivateWindowLocked()&&
                has(submitted,"Private Browsing Is Locked")&&!has(submitted,"Private fixture page");
            return FrameSubmissionResult{FrameSubmissionStatus::Presented, FrameSubmissionGuarantee::CompositorHandedOff, {}};
        };
        privateWindow.onSystemSessionEvent(SystemSessionEvent::ScreenLocked);
        if(!synchronousLockedFrame) return fail("Session lock did not request a synchronous locked frame");
        privateWindow.buildDrawList(priv, renderer);
        if (!privateWindow.isPrivateWindowLocked() || !has(priv,"Private Browsing Is Locked") ||
            has(priv,"Private fixture page") || has(priv,"Background Image"))
            return fail("System lock must obscure private content");
        const auto authCaps=queryDeviceAuthCapabilities();
        if (authCaps.inlinePasswordVerification) {
            if (authCaps.biometricsOrCompanion) {
                for (const auto& text:priv.texts) if (text.text=="Use Password...") {
                    auto press=InputEvent::signal(InputEvent::MouseDown);
                    press.x=text.x;press.y=text.y;privateWindow.onInput(press);
                    press.type=InputEvent::MouseUp;privateWindow.onInput(press);
                    break;
                }
                privateWindow.buildDrawList(priv,renderer);
            }
            auto enter=InputEvent::signal(InputEvent::KeyDown);
            enter.text="fixture-password"; enter.ch='f';
            privateWindow.onInput(enter);
            enter.text.clear(); enter.ch=0; enter.keyCode=KeyCode::Return;
            privateWindow.onInput(enter);
            if (!authCompletion || auth.submitted!="fixture-password")
                return fail("Private password must use the OS verification adapter");
            auto denied=std::exchange(authCompletion,{});
            denied({DeviceAuthStatus::Failed,{}});
            if (!privateWindow.isPrivateWindowLocked()) return fail("Failed private authentication unlocked tabs");
            privateWindow.onInput(enter);
            if (!authCompletion) return fail("Private lock did not permit retry");
            auto stale=std::exchange(authCompletion,{});
            privateWindow.onSystemSessionEvent(SystemSessionEvent::ScreenLocked);
            stale({DeviceAuthStatus::Matched,{}});
            if (!privateWindow.isPrivateWindowLocked()) return fail("Stale private authentication unlocked tabs");
            privateWindow.buildDrawList(priv,renderer);
            enter.keyCode=0; enter.ch='f'; enter.text="fixture-password";
            privateWindow.onInput(enter);
            enter.keyCode=KeyCode::Return; enter.ch=0; enter.text.clear();
            privateWindow.onInput(enter);
            if (!authCompletion) return fail("Private lock did not permit authentication after session relock");
            auto verified=std::exchange(authCompletion,{});
            verified({DeviceAuthStatus::Matched,{}});
            if (privateWindow.isPrivateWindowLocked()) return fail("Verified owner did not unlock Private Browsing");
        }
        privateWindow.onFrame = {};
    }

    constexpr float x = 271, y = 185;
    // The next drag and context menu use a fixed point. Wait for a tile to
    // return there. checkMovingFavoriteTargets covers clicks before it returns.
    auto firstFavoriteInPlace = [&] {
        return until([&] {
            const auto frame = draw();
            return std::any_of(frame.texts.begin(), frame.texts.end(), [&](const auto& t) {
                return t.toolbarCoverage && t.text.starts_with("Local") &&
                    std::abs(t.x - x) < .5f && std::abs(t.y - (y + 49)) < 1.f;
            });
        });
    };
    const auto before = bar.tabs.size();
    pointer(InputEvent::MouseDown, x, y);
    if (!bar.tabs[bar.selected].address.empty()) return fail("Favorite opened on press");
    pointer(InputEvent::MouseUp, x + 94, y);
    pointer(InputEvent::MiddleMouseDown, x, y);
    pointer(InputEvent::MiddleMouseUp, x + 94, y);
    if (bar.tabs.size() != before || !bar.tabs[bar.selected].address.empty()) return fail("Release outside opened a tile");
    pointer(InputEvent::MouseDown, x, y);
    pointer(InputEvent::MouseMove, x + 94, y);
    if (!has(draw(), "Show Less")) return fail("Dragging should expand the collapsed grid");
    app.onInput(InputEvent::signal(InputEvent::Cancel));
    if (!has(draw(), "Show All") || !app.bookmarksStore().all()[0].url.ends_with("#0"))
        return fail("Cancelled drag failed to restore original grid");
    if (!firstFavoriteInPlace()) return fail("Cancelled favorite did not return to its slot");
    pointer(InputEvent::MouseDown, x, y);
    pointer(InputEvent::MouseMove, x + 94, y);
    draw();
    pointer(InputEvent::MouseUp, x + 94, y);
    if (!has(draw(), "Show All") || !BookmarksStore().all()[0].url.ends_with("#1"))
        return fail("Favorite move did not persist or auto-collapse");
    if (!firstFavoriteInPlace()) return fail("Moved favorite did not fill the first slot");
    auto menu = [&](int index) {
        pointer(InputEvent::ContextMenu, x, y);
        special(KeyCode::Home);
        for (int i = 0; i < index; ++i) special(KeyCode::DownArrow);
        special(KeyCode::Return);
    };
    menu(2);
    if (!has(draw(), "Rename Favorite")) return fail("Missing Rename sheet");
    type("  Saved name  ");
    special(KeyCode::Return);
    if (BookmarksStore().all()[0].title != "Saved name") return fail("Renamed favorite did not persist");
    menu(3);
    if (!has(draw(), "Edit Address")) return fail("Missing Edit Address sheet");
    type("unused.example");
    special(KeyCode::Escape);
    if (!BookmarksStore().all()[0].url.ends_with("#1")) return fail("Cancelled edit changed favorite");
    pointer(InputEvent::MiddleMouseDown, x, y + 48);
    pointer(InputEvent::MiddleMouseUp, x, y + 48);
    if (bar.tabs.size() != before + 1 || !bar.tabs[bar.selected].address.ends_with("#1"))
        return fail("Middle-clicking a favorite label should open it in a selected tab");
    key('w');
    draw();
    menu(3);
    type("docs.example/guide");
    special(KeyCode::Return);
    if (BookmarksStore().all()[0].url != "https://docs.example/guide")
        return fail("Saved address was not normalized");
    menu(5);
    if (BookmarksStore().all().size() != 19) return fail("Context menu delete was not persisted");
    pointer(InputEvent::MouseMove, 241, 154, true);
    for (int i = 0; i < 10; ++i) app.tick(1.f / 60);
    pointer(InputEvent::MouseDown, 241, 154, true);
    pointer(InputEvent::MouseUp, 241, 154, true);
    if (BookmarksStore().all().size() != 18) return fail("Option badge delete was not persisted");

    auto labelPoint = [&](const std::string& text) {
        auto frame = draw();
        for (const auto& label : frame.texts)
            if (label.tier == 2 && label.text == text) return Vec2{label.x, label.y};
        return Vec2{-1, -1};
    };
    auto itemPoint = [&](safarium::ToolbarItem item) {
        for (int px = 0; px < 1200; ++px)
            if (bar.customizableItemAt({float(px), 26}) == item) return Vec2{float(px + 12), 26};
        return Vec2{-1, -1};
    };
    using Item = safarium::ToolbarItem;
    bar.onAction(BrowserToolbar::Action::CustomizeToolbar, -1);
    for (int i = 0; i < 48; ++i) app.tick(1.f / 120);
    auto home = labelPoint("Home");
    if (home.x < 0 || !bar.customizing) return fail("Customize Toolbar sheet did not open");
    hit(home.x, home.y);
    if (ToolbarCustomizationStore().isVisibleInToolbar(Item::home)) return fail("Palette click added Home");
    pointer(InputEvent::MouseDown, home.x, home.y);
    pointer(InputEvent::MouseMove, 1100, 26);
    pointer(InputEvent::MouseUp, 1100, 26);
    if (!ToolbarCustomizationStore().isVisibleInToolbar(Item::home) || ToolbarCustomizationStore(true).isVisibleInToolbar(Item::home))
        return fail("Regular toolbar edits must persist independently of private toolbars");
    auto origin = bar.actionButtonFrame(Item::home).center();
    pointer(InputEvent::MouseDown, origin.x, origin.y);
    pointer(InputEvent::MouseMove, 290, 26);
    if (bar.draggedItem != Item::home || bar.actionButtonFrame(Item::home).center().x >= 600 ||
        !ToolbarCustomizationStore().leftActionOrder.empty())
        return fail("Dragging Home should preview a left slot without persisting");
    pointer(InputEvent::MouseUp, 290, 26);
    if (bar.draggedItem || ToolbarCustomizationStore().leftActionOrder != std::vector<Item>{Item::home})
        return fail("Dragging Home must move the original action exactly once");
    auto done = labelPoint("Done");
    hit(done.x, done.y);
    if (!until([&] { return !bar.customizing; }) || itemPoint(Item::home).x < 0) return fail("Done did not expose the new Home item");
    app.settingsStore().data().homepage = "file://" + page.string();
    auto homeBtn = itemPoint(Item::home);
    hit(homeBtn.x, homeBtn.y);
    if (!until([&] { return bar.tabs[bar.selected].title == "Loaded"; })) return fail("Custom Home action did not navigate");
    const std::string jsSample = "Site <label> • \"Main\" \u2028 \u2029 🌍";
    app.executeActiveTabJs("document.title = " + Json::escape(jsSample, true));
    if (!until([&] { return bar.tabs[bar.selected].title == jsSample; }))
        return fail("JSStringLiteral failed to round-trip through the local renderer");

    TrackpadReplay replay;
    replay.onEvent = [&](const InputEvent& event){ app.onInput(event); };
    if (!replay.startScroll("40 12 0 0 .5 .5 8",{0,0,1200,800})) return fail("Replay spec");
    for (int i=0;i<40 && replay.active();++i) replay.tick(.008);
    if (!until([&] { return !app.isActiveWebLoading() && bar.tabs[bar.selected].title == "Loaded"; }))
        return fail("Pull at the top did not reload the current document");

    key('=');
    key('=');
    if (app.zoomPercent() != 125) return fail("Keyboard zoom should use the source's discrete levels");
    key('-');
    if (app.zoomPercent() != 115) return fail("Zoom out skipped a level");
    key('0');
    bar.onAction(BrowserToolbar::Action::CustomizeToolbar, -1);
    for (int i = 0; i < 48; ++i) app.tick(1.f / 120);
    auto reset = labelPoint("… or drag the default set into the toolbar.");
    pointer(InputEvent::MouseDown, reset.x + 70, reset.y + 55);
    pointer(InputEvent::MouseMove, 600, 26);
    pointer(InputEvent::MouseUp, 600, 26);
    special(KeyCode::Escape);
    if (!until([&] { return !bar.customizing; }) || ToolbarCustomizationStore().isVisibleInToolbar(Item::home))
        return fail("Reset or Escape left toolbar customizations applied");
    app.navigateActiveTab("");
    draw();
    auto shield = itemPoint(Item::privacyReport);
    if (shield.x < 0) return fail("No default privacy shield");
    hit(shield.x, shield.y);
    if (!has(draw(), "No known trackers found on this webpage") || !has(draw(), "Privacy Report…"))
        return fail("Privacy shield did not present the popup");
    if (!until([&] { return labelPoint("Privacy Report…").y > 205; }))
        return fail("Privacy popover footer did not settle");
    const auto reportButton = labelPoint("Privacy Report…");
    const auto websiteButton = labelPoint("Website Settings…");
    pointer(InputEvent::MouseDown, reportButton.x, reportButton.y);
    if (!has(draw(), "Privacy Report…")) return fail("Privacy Report activated on touch-down");
    pointer(InputEvent::MouseMove, websiteButton.x, websiteButton.y);
    pointer(InputEvent::MouseUp, websiteButton.x, websiteButton.y);
    if (!has(draw(), "Privacy Report…"))
        return fail("Dragging across the privacy footer incorrectly activated a button");
    pointer(InputEvent::MouseDown, reportButton.x, reportButton.y);
    pointer(InputEvent::MouseMove, websiteButton.x, websiteButton.y);
    pointer(InputEvent::MouseMove, reportButton.x, reportButton.y);
    pointer(InputEvent::MouseUp, reportButton.x, reportButton.y);
    if (!has(draw(), "Trackers")) return fail("Re-entering the captured Privacy Report button did not activate it");
    app.setPrivacySheetOpen(false, true);
    hit(shield.x, shield.y);
    special(KeyCode::Escape);
    if (!until([&] {return !has(draw(), "Privacy Report…");})) return fail("Privacy popup did not dismiss");

    auto& report = app.privacyEngine();
    for (int n = 0; n < 14; ++n) report.recordEvent("trackerBlocked","site"+std::to_string(n)+".example","doubleclick.net","advertising");
    app.setPrivacySheetOpen(true);
    if (!has(draw(),"14 websites") || !has(draw(),"Trackers Prevented on site0.example"))
        return fail("Report did not select the first ranked website");
    auto row = labelPoint("site0.example");
    auto scroll = InputEvent::signal(InputEvent::Scroll);
    scroll.x = row.x; scroll.y = row.y; scroll.dy = -12; // One AppKit line in host units.
    const auto reportSecondRow = labelPoint("site1.example");
    app.onInput(scroll);
    if (std::abs(reportSecondRow.y - labelPoint("site1.example").y - 40) > 1)
        return fail("Report did not apply a full mouse wheel line");
    for (int i = 0; i < 20; ++i) app.onInput(scroll);
    auto last = labelPoint("site9.example");
    if (last.x < 0) return fail("Report still limited to the first rows");
    hit(last.x,last.y);
    if (!has(draw(),"Trackers Prevented on site9.example")) return fail("Scrolled report selection missed row");
    auto trackers = labelPoint("Trackers");
    hit(trackers.x,trackers.y);
    if (!has(draw(),"Observed Tracker Hosts") || !has(draw(),"Websites Contacting google.com"))
        return fail("Tracker details not populated");
    key('f');
    auto filter = InputEvent::signal(InputEvent::KeyDown);
    filter.text = "unmatched";
    app.onInput(filter);
    if (!has(draw(),"No Matches for \"unmatched\"")) return fail("Privacy report search was not applied");
    special(KeyCode::Escape);
    auto clear = labelPoint("Clear Report");
    hit(clear.x,clear.y);
    if (!has(draw(),"No Trackers Prevented Yet") || report.summary().totalBlockedRequests)
        return fail("Clear Report did not refresh both panes");
    special(KeyCode::Escape);
    magnify(ScrollPhase::Began,0);
    magnify(ScrollPhase::Changed,-.02f);
    magnify(ScrollPhase::Changed,-.65f);
    const auto heldGrid = draw();
    if (!bar.overviewActive || has(heldGrid, "Search Tabs"))
        return fail("Search Tabs should stay hidden while holding the grid");
    if (heldGrid.backdrop.style != uint32_t(BackdropStyle::BehindWindowBlur))
        return fail("Pinching the Start Page into overview disabled window blur");
    magnify(ScrollPhase::Ended,0);
    if (!app.isTabOverviewOpen()) return fail("Inward pinch on Start Page should commit overview");
    for (int i=0;i<20;++i) app.tick(.016f);
    auto overviewAddCard = [](const DrawList& frame) {
        return std::any_of(frame.texts.begin(), frame.texts.end(), [](const auto& label) {
            return label.text == "sf:plus" && label.sizePt >= 30;
        });
    };
    if (!overviewAddCard(draw())) return fail("Overview should provide an add-card when unfiltered");
    auto overviewSearch = labelPoint("Search Tabs");
    if (overviewSearch.x < 0) return fail("Overview search field missing");
    hit(overviewSearch.x, overviewSearch.y);
    filter.text = "no-overview-match-fixture";
    app.onInput(filter);
    if (overviewAddCard(draw())) return fail("Filtered overview should hide the add-card");
    hit(1200 - 9 - 15, overviewSearch.y);
    if (!overviewAddCard(draw())) return fail("Clearing overview search should restore the add-card");
    magnify(ScrollPhase::Began,0);
    magnify(ScrollPhase::Changed,.02f);
    const auto heldCard = draw();
    if (has(heldCard, "Search Tabs")) return fail("Spreading the selected card should hide Search Tabs immediately");
    if (heldCard.backdrop.style != uint32_t(BackdropStyle::BehindWindowBlur))
        return fail("Spreading the Start Page out of overview disabled window blur");
    magnify(ScrollPhase::Changed,.85f);
    magnify(ScrollPhase::Ended,0);
    if (app.isTabOverviewOpen()) return fail("Outward pinch should exit overview");
    for (int i=0;i<20;++i) app.tick(.016f);

    app.setSidebarOpen(true, true);
    app.setSidebarMode(SidebarMode::Bookmarks);
    auto headerPoint = [&](const std::string& symbol) {
        for (const auto& label : draw().texts)
            if (label.text == symbol && label.x < 240 && label.y > 52) return Vec2{label.x, label.y};
        return Vec2{-1, -1};
    };
    const auto more = headerPoint("sf:ellipsis");
    if (more.x < 0) return fail("Bookmarks sidebar header menu button missing");
    const auto backHeader = headerPoint("sf:chevron.backward");
    if (backHeader.x < 0) return fail("Bookmarks sidebar back button missing");
    auto headerOpacity = [&](Vec2 point) {
        for (const auto& rect : draw().uiOverlayRects) {
            if (rect.w == 26 && rect.h == 26 && rect.radius == 13 &&
                std::abs(rect.x + 13 - point.x) < 1 && std::abs(rect.y + 13 - point.y) < 1)
                return rect.fillColor.w;
        }
        return -1.f;
    };
    pointer(InputEvent::MouseMove, 400, 420);
    const float resting = headerOpacity(backHeader);
    if ((resting != .085f && resting != .11f) || headerOpacity(more) != resting)
        return fail("Bookmarks header buttons must share the same circular fill at rest");
    pointer(InputEvent::MouseMove, more.x, more.y);
    const float hovered = headerOpacity(more);
    if (hovered <= resting || headerOpacity(backHeader) != resting)
        return fail("Only the hovered sidebar button should highlight");
    pointer(InputEvent::MouseDown, more.x, more.y);
    const float headerPressed = headerOpacity(more);
    if (headerPressed <= hovered || headerOpacity(backHeader) != resting)
        return fail("Only the pressed sidebar button should highlight");
    if (has(draw(), "Show Favorites")) return fail("Sidebar More should wait for mouse up");
    pointer(InputEvent::MouseUp, more.x, more.y);
    if (!has(draw(), "Show Favorites")) return fail("Sidebar More did not activate on mouse up");
    special(KeyCode::Escape);
    if (headerOpacity(more) != hovered) return fail("Closing More should restore its hover background");
    pointer(InputEvent::MouseDown, backHeader.x, backHeader.y);
    if (headerOpacity(backHeader) != headerPressed || headerOpacity(more) != resting)
        return fail("Back and More should share a pressed style");
    if (headerPoint("sf:chevron.backward").x < 0) return fail("Sidebar Back should wait for mouse up");
    pointer(InputEvent::MouseUp, backHeader.x, backHeader.y);
    if (headerPoint("sf:chevron.backward").x >= 0) return fail("Sidebar Back did not activate on mouse up");
    app.setSidebarOpen(false, true);

    app.setSettingsSheetOpen(true);
    auto chooseSetting = [&](const char* name) {
        auto p = labelPoint(name);
        if (p.x<0) return false;
        hit(p.x,p.y);
        return true;
    };
    if (!chooseSetting("Security") || !chooseSetting("Enable JavaScript") || BrowserSettingsStore().data().enableJavaScript ||
        !chooseSetting("Enable JavaScript") || !BrowserSettingsStore().data().enableJavaScript)
        return fail("Security preference click and restoration");
    if (!chooseSetting("AutoFill") || labelPoint("User names and passwords").x<0 ||
        !chooseSetting("Privacy") || labelPoint("Trim cross-origin referrers").x<0 ||
        !chooseSetting("Advanced Settings") || !chooseSetting("Use Global Privacy Control") ||
        !BrowserSettingsStore().data().globalPrivacyControl || !chooseSetting("Use Global Privacy Control") ||
        !chooseSetting("Show features for web developers") || !chooseSetting("Developer") ||
        labelPoint("Open Web Inspector in separate window").x<0)
        return fail("Privacy, AutoFill, Advanced, and Developer preference navigation");
    auto tabButton = labelPoint("Tabs");
    if (tabButton.x < 0) return fail("Settings is missing the Tabs pane");
    hit(tabButton.x,tabButton.y);
    for (auto title : {"Separate","Vertical","Compact"}) {
        auto item = labelPoint(title);
        if (item.x < 0) return fail("Tabs pane is missing layout cards");
        hit(item.x,item.y);
        auto name = std::string(title);
        name[0] = char(std::tolower(name[0]));
        if (BrowserSettingsStore().data().tabLayout != name || bar.tabLayout != name)
            return fail("Tabs pane preference did not persist or update toolbar");
    }
    special(KeyCode::Escape);
    // Native settings/report windows are independent and retain their identity on reopening.
    std::shared_ptr<SafariumApp> preferenceWindow, privacyWindow;
    app.onOpenWindow = [&](std::shared_ptr<PlatformApp> ptr, WindowKind kind) {
        if (kind != WindowKind::Independent) return false;
        auto window = std::static_pointer_cast<SafariumApp>(ptr);
        if (window->windowConfig().title == "Privacy Report") privacyWindow = window;
        else {
            preferenceWindow = window;
            window->recordedWindow.emplace();
        }
        return true;
    };
    app.setSettingsTab(0);
    app.setSettingsSheetOpen(true);
    if (!preferenceWindow || preferenceWindow->windowConfig().defaultWidth != 880 ||
        preferenceWindow->windowConfig().resizable || app.isSettingsSheetOpen())
        return fail("Settings did not create the source independent preferences window");
    preferenceWindow->setSettingsTab(1);
    const auto& windowState = *preferenceWindow->recordedWindow;
    if (windowState.title != "Search" || windowState.height != 414 || !windowState.resize.preserveTopEdge)
        return fail("Settings pane did not request native resizing with a fixed top edge");
    app.setSettingsSheetOpen(true);
    if (!windowState.activated) return fail("Settings did not activate the existing window");
    app.setPrivacySheetOpen(true);
    if (!privacyWindow || privacyWindow->windowConfig().defaultWidth != 820 ||
        privacyWindow->windowConfig().defaultHeight != 580)
        return fail("Privacy Report did not create the source independent window");
    DrawList windowDraw;
    privacyWindow->buildDrawList(windowDraw, renderer);
    if (!has(windowDraw, "Privacy Report") || !has(windowDraw, "Privacy Settings…") || has(windowDraw, "Done"))
        return fail("Privacy Report rendered the altered modal header/footer");
    app.onOpenWindow = {};
    preferenceWindow.reset();
    privacyWindow.reset();
    // The file-panel adapter is exercised with a headless native-service backend.
    auto& [requestedFileDialog, fileCompletion] = app.filePanel.emplace();
    auto clickLabel = [&](const std::string& prefix, float maxX = 10000.f) {
        for (const auto& label : draw().texts) if (label.text.starts_with(prefix) && label.x < maxX) {
            hit(label.x + 2, label.y);
            return true;
        }
        return false;
    };
    app.setSidebarOpen(true, true);
    app.setSidebarMode(SidebarMode::Bookmarks);
    const auto importFile = page.parent_path() / "file-dialog-fixture.html";
    std::ofstream(importFile) << R"(<DL><p><DT><A HREF="https://file-dialog.example.test/">File fixture</A></DL>)";
    if (!clickLabel("sf:ellipsis", 240) || !clickLabel("Import Browsing") || !fileCompletion ||
        requestedFileDialog.mode != FileDialogMode::OpenFilesAndFolders || requestedFileDialog.acceptLabel != "Import")
        return fail("Source import native file-panel routing");
    { auto done = std::exchange(fileCompletion, {}); done({FileDialogStatus::Accepted, {importFile.string()}, {}}); }
    if (app.isFileDialogOpen() || !app.bookmarksStore().isBookmarked("https://file-dialog.example.test/"))
        return fail("Native file-panel import callback did not save bookmarks");
    const auto exportFile = page.parent_path() / "native-export.html";
    std::ofstream(exportFile) << "Replace this fixture";
    if (!clickLabel("sf:ellipsis", 240) || !clickLabel("Export Bookmarks") || !fileCompletion ||
        requestedFileDialog.mode != FileDialogMode::SaveFile || requestedFileDialog.suggestedName != "Safarium Bookmarks.html")
        return fail("Source export native save-panel routing");
    { auto done = std::exchange(fileCompletion, {}); done({FileDialogStatus::Accepted, {exportFile.string()}, {}}); }
    std::ifstream exported(exportFile);
    if (std::string(std::istreambuf_iterator<char>(exported), {}).find("File fixture") == std::string::npos)
        return fail("Native save-panel callback did not write the accepted export");
    app.filePanel.reset();
    app.setReducedMotion(true);
    app.setSidebarOpen(false);
    draw();
    if (bar.sidebarInset > .01f) return fail("Reduce Motion sidebar closure did not snap");
    app.setReducedMotion(false);

    // The actual CEF prompt is presented by the library alert, preserving its input/result path.
    const auto dialogFile = page.parent_path() / "dialog-fixture.html";
    std::ofstream(dialogFile) << "<!doctype html><title>Dialog fixture loaded</title><h1>Dialog test</h1>";
    app.navigateActiveTab("file://" + dialogFile.string());
    if (!until([&] { return bar.tabs[bar.selected].title == "Dialog fixture loaded" && !app.isActiveWebLoading(); }))
        return fail("Dialog fixture did not load");
    app.executeActiveTabJs("document.title = 'Prompt ' + prompt('Local prompt', 'Default');");
    if (!until([&] { return app.isJsDialogOpen(); }) || app.activeJsDialog().type != WebJsDialogType::Prompt)
        return fail("CEF prompt did not present an alert");
    draw();
    key('a'); type("Response"); special(KeyCode::Return);
    if (!until([&] { return !app.isJsDialogOpen() && bar.tabs[bar.selected].title == "Prompt Response"; }))
        return fail("CEF prompt did not return edited text");
    app.executeActiveTabJs("document.title = 'Confirm ' + confirm('Local confirmation');");
    if (!until([&] { return app.isJsDialogOpen(); })) return fail("CEF confirmation did not present an alert");
    special(KeyCode::Escape);
    if (!until([&] { return !app.isJsDialogOpen() && bar.tabs[bar.selected].title == "Confirm false"; }))
        return fail("CEF confirmation cancellation did not return to the page");
    app.executeActiveTabJs("window.liveMarker=93; window.onbeforeunload=e=>{e.preventDefault();e.returnValue='';}; document.title='Before unload ready';");
    if (!until([&] { return bar.tabs[bar.selected].title == "Before unload ready"; })) return fail("Before-unload fixture setup");
    hit(600, 220);
    app.navigateActiveTab("file://" + page.string());
    if (!until([&] { return app.isJsDialogOpen(); }) || app.activeJsDialog().type != WebJsDialogType::BeforeUnload)
        return fail("CEF before-unload confirmation did not present the source warning");
    special(KeyCode::Escape);
    if (!until([&] { return !app.isJsDialogOpen() && bar.tabs[bar.selected].address.ends_with("dialog-fixture.html"); }))
        return fail("Canceled before-unload did not restore the active address");
    app.executeActiveTabJs("window.onbeforeunload=null; document.title=window.liveMarker===93?'Still here':'Lost page';");
    if (!until([&] { return bar.tabs[bar.selected].title == "Still here"; })) return fail("Before-unload cancellation lost the original page");
    app.executeActiveTabJs("navigator.geolocation.getCurrentPosition(()=>document.title='Location unexpected', e=>document.title='Location '+e.code);");
    if (!until([&] { return app.isPermissionDialogOpen(); })) return fail("CEF location permission did not present the source alert");
    special(KeyCode::Escape);
    if (!until([&] { return !app.isPermissionDialogOpen() && bar.tabs[bar.selected].title == "Location 1"; }))
        return fail("Denied location permission did not return to the requesting document");
    PageFailureState problem;
    problem.fail({"https://example.com/", -3, {}});
    if (problem.error()) return fail("Aborted navigation became an error page");
    problem.rendererTerminated(WebRenderTermination::EvictedForMemory, retryUrl);
    if (!problem.takeRecovery() || problem.bannerHeight()) return fail("Memory eviction should recover quietly");
    problem.rendererTerminated(WebRenderTermination::Crashed, retryUrl);
    if (!problem.takeRecovery() || problem.takeRecovery() || problem.bannerHeight() != 36)
        return fail("First crash should recover exactly once and display a banner");
    problem.rendererTerminated(WebRenderTermination::Crashed, retryUrl);
    if (!problem.error() || problem.error()->errorCode != PageFailureState::kRepeatedRendererCrash || problem.takeRecovery())
        return fail("Repeated crash must stop the reload loop");
    problem.clearError();
    problem.setResponsive(false);
    auto action = InputEvent::signal(InputEvent::MouseDown);
    action.x = 756; action.y = 18;
    lg::Rect bounds{0, 0, 800, 36};
    if (problem.bannerInput(action, bounds) != PageBannerAction::Consumed) return fail("Hung page banner missed press");
    action.type = InputEvent::MouseUp;
    if (problem.bannerInput(action, bounds) != PageBannerAction::Reload || problem.bannerHeight())
        return fail("Hung page reload did not dismiss banner");
    if (exerciseExtensions(app, page, renderer)) return 1;
    // Exercise the source history page without navigating to the synthetic fixture URLs.
    SafariumApp historyView;
    historyView.setViewport(1200,800);
    const double now=notificationTime();
    const std::string oldMatch="https://matching-history.example.test/", oldOther="https://other-history.example.test/";
    if(!historyView.historyStore().mergeImported({
        {"https://today-history.example.test/","Today history fixture",1,now},
        {oldMatch,"Older matching fixture",1,now-3*86400},
        {oldOther,"Older distinct fixture",1,now-3*86400}})) return fail("History fixture import failed");
    historyView.openHistoryPage();
    DrawList history;
    auto historyDraw=[&]{historyView.buildDrawList(history,renderer);};
    auto historyClick=[&](std::string label,int count=1){
        for(const auto& call:history.texts) if(call.text==label) {
            auto e=InputEvent::signal(InputEvent::MouseDown);
            e.x=call.x+(call.align==0?5:0);e.y=call.y;e.clickCount=count;
            historyView.onInput(e);e.type=InputEvent::MouseUp;historyView.onInput(e);
            return true;
        }
        return false;
    };
    historyDraw();
    if(!has(history,"Website")||!has(history,"Address")||!has(history,"Last Visited Today")||
       !has(history,"Today history fixture")||has(history,"Older matching fixture"))
        return fail("History day grouping or initial collapsed state");
    historyView.openHistoryPage();
    if(historyView.toolbar().tabs.size()!=1) return fail("History action did not reuse the existing history tab");
    {
        const auto button = std::find_if(history.texts.begin(), history.texts.end(),
            [](const auto& t) { return t.text == "Clear History..."; });
        if (button == history.texts.end()) return fail("Missing history clear button");
        const Vec2 p{button->x,button->y};
        auto send = [&](InputEvent::Type type, float dx, float dy) {
            auto e = InputEvent::signal(type);
            e.x = p.x + dx; e.y = p.y + dy;
            historyView.onInput(e);
            historyDraw();
            std::vector<GlassCmdGPU> pressed;
            for (const auto& g : history.glassMain)
                if (g.pressAmount > .5f && g.hdrPressShine > 0) pressed.push_back(g);
            return pressed;
        };
        const auto down = send(InputEvent::MouseDown, 0, 0);
        const auto edge = send(InputEvent::MouseMove, 90, 0);
        const auto far = send(InputEvent::MouseMove, 120, 90);
        if (down.size()!=1 || edge.size()!=1 || far.size()!=1)
            return fail("History drag lost capture or lit the search field");
        const auto& side = edge[0].shapes[0];
        const auto& cap = far[0].shapes[0];
        const float rim = std::hypot(far[0].pointerX - (cap.cx + cap.hx - cap.hy), far[0].pointerY - cap.cy);
        if (cap.scale != 1 || cap.stretchX != 1 || cap.stretchY != 1 ||
            std::abs(edge[0].pointerX - side.cx - side.hx) > .01f ||
            far[0].pointerY <= cap.cy || std::abs(rim - cap.hy) > .01f)
            return fail("History drag must keep the shine on the fixed-size button rim");
        if (!send(InputEvent::MouseUp, 120, 90).empty() || has(history, "Last Hour"))
            return fail("Outside release retained the press or opened Clear History");
    }
    if(!historyClick("Search")) return fail("History search field missing");
    auto historyFilter=InputEvent::signal(InputEvent::KeyDown);
    historyFilter.text="Older matching";historyFilter.ch='O';
    historyView.onInput(historyFilter);
    historyDraw();
    if(!has(history,"Older matching fixture")||has(history,"Older distinct fixture")||has(history,"Today history fixture"))
        return fail("History search did not expand only matching entries");
    if(!historyClick("Older matching fixture")) return fail("History outline row not selectable");
    auto erase=InputEvent::signal(InputEvent::KeyDown);erase.keyCode=KeyCode::Backspace;
    historyView.onInput(erase);
    historyDraw();
    if(!has(history,"No Matching History")||!historyView.historyStore().search(oldMatch).empty()||
       historyView.historyStore().search(oldOther).empty()) return fail("History deletion did not respect selected row");
    historyView.setClearHistorySheetOpen(true);
    historyDraw();
    if(!has(history,"Last Hour")||!has(history,"Clear History")) return fail("Clear History source default/range");
    historyView.setClearHistorySheetOpen(false);

    // Live CEF verification: background tab thumbnail capture + background media deferral + per-tab mute.
    {
        auto bgPage = page.parent_path() / "bg_media.html";
        {
            std::ofstream out(bgPage);
            out << "<!doctype html><html><head><title>BGInit</title></head>"
                << "<body style='margin:0;background:#1a4b8c;color:#fff;font:700 64px system-ui;'>"
                << "<div style='padding:80px;background:linear-gradient(135deg,#ff4d4d,#1a4b8c);'>BG THUMBNAIL</div>"
                << "<video id='v' autoplay playsinline width='320' height='180'></video>"
                << "<script>"
                << "window.__playFired=0;"
                << "const v=document.getElementById('v');"
                << "v.addEventListener('play',()=>{window.__playFired++;});"
                << "try{const p=v.play();if(p&&p.catch)p.catch(()=>{});}catch(_){}"
                << "const sync=()=>{document.title='BG:'+(v.paused?'paused':'playing')+':'+window.__playFired;};"
                << "sync(); setInterval(sync, 120);"
                << "</script></body></html>";
        }
        auto openerPage = page.parent_path() / "bg_opener.html";
        {
            std::ofstream out(openerPage);
            out << "<!doctype html><html><head><title>Opener</title></head>"
                << "<body style='margin:0'>"
                << "<a id='lnk' href='file://" << bgPage.string() << "' "
                << "style='display:block;width:100vw;height:100vh;background:#222;color:#fff'>Open BG</a>"
                << "</body></html>";
        }
        app.setTabOverviewOpen(false, true);
        app.settingsStore().data().activateNewTabs = false;
        while (bar.tabs.size() > 1) app.closeTab(int(bar.tabs.size()) - 1);
        app.selectTab(0);
        app.navigateActiveTab("file://" + openerPage.string());
        if (!until([&] { return !app.isActiveWebLoading() && bar.tabs[0].title == "Opener"; }))
            return fail("Opener page failed to load for background tab test");

        // Open bg_media.html in a background tab (exact path used by Cmd+click / middle-click / context menu).
        app.openBackgroundTab("file://" + bgPage.string());
        if (!until([&] { return bar.tabs.size() == 2; }))
            return fail("openBackgroundTab did not open a background tab");
        if (bar.selected != 0)
            return fail("Background tab unexpectedly stole active selection");
        if (!until([&] { return bar.tabs[1].title.starts_with("BG:"); }))
            return fail("Background tab did not finish loading");
        // Auto-mute for background load must NOT show as user-muted in the UI.
        if (app.isTabMuted(1))
            return fail("Background auto-mute leaked into user isTabMuted()");
        // Media must remain paused while the tab has never been activated.
        if (bar.tabs[1].title != "BG:paused:0")
            return fail("Background tab started media before first activation");

        // Open Tab Overview and verify the background tab renders a real thumbnail image (not empty placeholder).
        app.setTabOverviewOpen(true, true);
        bool bgHasOverviewImage = until([&] {
            DrawList ov;
            app.buildDrawList(ov, renderer);
            int mainImages = 0;
            for (const auto& img : ov.images) {
                if (img.style.layer == ImageLayer::Main && img.image && img.image.width() > 64) ++mainImages;
            }
            return mainImages >= 2;
        });
        if (!bgHasOverviewImage)
            return fail("Background tab thumbnail remained empty in Tab Overview");
        // Capturing the background thumbnail must NOT ungate background media playback.
        if (bar.tabs[1].title != "BG:paused:0")
            return fail("Background snapshot capture accidentally triggered media playback");

        app.setTabOverviewOpen(false, true);
        // Per-tab audio mute toggle affects only the target tab.
        app.toggleMuteTab(1);
        if (!app.isTabMuted(1) || app.isTabMuted(0) || !bar.tabs[1].pageIndicator)
            return fail("Per-tab mute toggle did not update only the target tab");
        app.toggleMuteTab(1);
        if (app.isTabMuted(1))
            return fail("Per-tab unmute did not clear mute state");

        // Real CEF middle-click and Cmd+click on a link must flow through OnOpenURLFromTab into background tabs.
        auto linkPage = page.parent_path() / "link_click.html";
        std::ofstream(linkPage)
            << "<!doctype html><title>LinkHost</title>"
            << "<body style='margin:0'><a href='file://" << page.string()
            << "' style='display:block;width:100vw;height:100vh'>Open</a></body>";
        while (bar.tabs.size() > 1) app.closeTab(int(bar.tabs.size()) - 1);
        app.selectTab(0);
        app.navigateActiveTab("file://" + linkPage.string());
        if (!until([&] { return !app.isActiveWebLoading() && bar.tabs[0].title == "LinkHost" && app.hasActiveWebFrame(); }))
            return fail("LinkHost page failed to load for middle-click test");
        {
            InputEvent mv = InputEvent::signal(InputEvent::MouseMove);
            mv.x = 400; mv.y = 300;
            app.onInput(mv);
            app.tick(0.016f);
            std::this_thread::sleep_for(std::chrono::milliseconds(50)); app.tick(0.016f);
            InputEvent md = InputEvent::signal(InputEvent::MiddleMouseDown);
            md.x = 400; md.y = 300; md.clickCount = 1;
            app.onInput(md);
            app.tick(0.016f);
            std::this_thread::sleep_for(std::chrono::milliseconds(50)); app.tick(0.016f);
            InputEvent mu = InputEvent::signal(InputEvent::MiddleMouseUp);
            mu.x = 400; mu.y = 300; mu.clickCount = 1;
            app.onInput(mu);
            if (!until([&] { return bar.tabs.size() == 2; }))
                return fail("Middle-clicking a web link did not open a new tab via OnOpenURLFromTab");
            if (bar.selected != 0)
                return fail("Middle-clicking a web link unexpectedly activated the new tab");
        }
        {
            InputEvent ld = InputEvent::signal(InputEvent::MouseDown);
            ld.x = 400; ld.y = 300; ld.clickCount = 1; ld.cmd = true;
            app.onInput(ld);
            app.tick(0.016f);
            std::this_thread::sleep_for(std::chrono::milliseconds(50)); app.tick(0.016f);
            InputEvent lu = InputEvent::signal(InputEvent::MouseUp);
            lu.x = 400; lu.y = 300; lu.clickCount = 1; lu.cmd = true;
            app.onInput(lu);
            if (!until([&] { return bar.tabs.size() == 3; }))
                return fail("Cmd+clicking a web link did not open a new tab via OnOpenURLFromTab");
            if (bar.selected != 0)
                return fail("Cmd+clicking a web link unexpectedly activated the new tab");
        }
#ifdef __APPLE__
        // Real CEF macOS Cocoa text editing shortcuts (Opt+Backspace, Cmd+Backspace, Cmd+Z) on <input>.
        auto editPage = page.parent_path() / "edit_keys.html";
        std::ofstream(editPage)
            << "<!doctype html><title>EditKeys</title>"
            << "<body><input id='t' value='hello world' autofocus style='width:300px;height:40px'>"
            << "<script>const i=document.getElementById('t');i.focus();i.setSelectionRange(i.value.length,i.value.length);"
            << "const sync=()=>{document.title='VAL:'+i.value+'|';};i.addEventListener('input',sync);sync();</script></body>";
        while (bar.tabs.size() > 1) app.closeTab(int(bar.tabs.size()) - 1);
        app.selectTab(0);
        app.navigateActiveTab("file://" + editPage.string());
        if (!until([&] { return !app.isActiveWebLoading() && bar.tabs[0].title == "VAL:hello world|" && app.hasActiveWebFrame(); }))
            return fail("EditKeys page failed to load");
        {
            InputEvent cl = InputEvent::signal(InputEvent::MouseDown);
            cl.x = 200; cl.y = 80; cl.clickCount = 1;
            app.onInput(cl);
            InputEvent cu = InputEvent::signal(InputEvent::MouseUp);
            cu.x = 200; cu.y = 80; cu.clickCount = 1;
            app.onInput(cu);
            app.tick(0.016f);
            std::this_thread::sleep_for(std::chrono::milliseconds(50)); app.tick(0.016f);

            InputEvent kd = InputEvent::signal(InputEvent::KeyDown);
            kd.keyCode = KeyCode::Backspace; kd.alt = true;
            app.onInput(kd);
            if (!until([&] { return bar.tabs[0].title == "VAL:hello |"; })) {
                std::cerr << "After Opt+Backspace title=" << bar.tabs[0].title << "\n";
                return fail("Opt+Backspace did not delete word backward in web input");
            }
            InputEvent cmdBs = InputEvent::signal(InputEvent::KeyDown);
            cmdBs.keyCode = KeyCode::Backspace; cmdBs.cmd = true;
            app.onInput(cmdBs);
            if (!until([&] { return bar.tabs[0].title == "VAL:|"; })) {
                std::cerr << "After Cmd+Backspace title=" << bar.tabs[0].title << "\n";
                return fail("Cmd+Backspace did not delete to beginning of line in web input");
            }
            InputEvent undo = InputEvent::signal(InputEvent::KeyDown);
            undo.ch = 'z'; undo.cmd = true;
            app.onInput(undo);
            if (!until([&] { return bar.tabs[0].title == "VAL:hello |"; })) {
                std::cerr << "After Cmd+Z title=" << bar.tabs[0].title << "\n";
                return fail("Cmd+Z did not undo in web input");
            }
        }
#endif
    }
    // Live Chromium background tab thumbnail capture + duplicate tab + session restore persistence test.
    {
        auto bgPage = page.parent_path() / "bg_thumbnail_test.html";
        std::ofstream(bgPage)
            << "<!doctype html><html><head><title>Build Desktop Apps (macOS, Windows &amp; Linux) - Background</title>"
            << "<style>body{margin:0;background:#f6f8fa;font-family:sans-serif}"
            << ".hd{height:72px;background:#161b22;color:#fff;padding:20px;font-size:24px;font-weight:700}"
            << ".card{margin:28px;padding:28px;border-radius:16px;background:#0969da;color:#fff;font-size:22px}"
            << "</style></head><body><div class='hd'>GitHub Actions</div>"
            << "<div class='card'>Build Desktop Apps (macOS, Windows &amp; Linux)</div></body></html>";
        const std::string bgUrl = "file://" + bgPage.string();
        app.selectTab(0);
        app.executeActiveTabJs(
            "document.body.innerHTML='<a id=\"bgLink\" href=\"" + bgUrl +
            "\" style=\"position:fixed;left:40px;top:40px;width:260px;height:80px;display:block;background:#0969da;color:#fff\">Open BG</a>';"
            "document.title='BGLinkReady';");
        if (!until([&] { return bar.tabs[0].title == "BGLinkReady"; }))
            return fail("Background thumbnail link fixture did not load");
        const size_t tabsBefore = bar.tabs.size();
        // Cmd+Click link to open in a REAL background CEF tab (startActive=false, WasHidden(true) from creation).
        auto cmdDown = InputEvent::signal(InputEvent::MouseDown);
        cmdDown.x = 120; cmdDown.y = 110; cmdDown.cmd = true;
        app.onInput(cmdDown);
        auto cmdUp = InputEvent::signal(InputEvent::MouseUp);
        cmdUp.x = 120; cmdUp.y = 110; cmdUp.cmd = true;
        app.onInput(cmdUp);
        if (!until([&] { return bar.tabs.size() == tabsBefore + 1; }))
            return fail("Cmd+click did not open background tab");
        const int bgIdx = 1;
        if (bar.selected == bgIdx)
            return fail("Cmd+click unexpectedly activated background tab");
        // Never activate bgIdx — verify real Chromium OSR captures a meaningful off-screen thumbnail!
        app.setTabOverviewOpen(true, true);
        if (!until([&] {
            draw();
            return app.hasTabThumbnail(bgIdx);
        })) return fail("Background CEF tab never captured a real thumbnail in Tab Overview");
        // Duplicate the background tab while in Overview and persist session to disk.
        app.setTabOverviewOpen(false, true);
        const int dupIdx = app.duplicateTab(bgIdx);
        if (dupIdx < 0 || !app.hasTabThumbnail(dupIdx))
            return fail("Duplicated tab lost thumbnail immediately after duplication");
        app.selectTab(0);
        app.saveSession();
        // Simulate cold restart: clear in-memory thumbnail LRU and reload the tab group so inactive tabs are lazy.
        app.clearThumbnailMemoryCache();
        if (!app.loadTabGroup(0))
            return fail("loadTabGroup failed during session-restore thumbnail check");
        app.setTabOverviewOpen(true, true);
        const auto restoredFrame = draw();
        for (int i = 0; i < int(bar.tabs.size()); ++i) {
            if (bar.tabs[i].address == bgUrl && !app.hasTabThumbnail(i))
                return fail("Session-restored tab missed its disk-persisted thumbnail on frame 0");
        }
        if (const char* capPath = std::getenv("SAFARIUM_LIVE_OVERVIEW_CAPTURE"); capPath && *capPath) {
            renderer.captureNextFrameToPNG(capPath);
            renderer.renderImmediate(restoredFrame, true);
        }
        app.setTabOverviewOpen(false, true);
    }
    return materialFailure;
}

// Exercise the same renderer decision as the macOS display link. Two
// consecutive clean frames allow it to pause, provided no capture is due.
static int exerciseIdleFrames(SafariumApp& app, const fs::path& page, Renderer& renderer) {
    auto& bar = app.toolbar();
    app.setViewport(1200, 800);
    DrawList frame;
    auto draw = [&] {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, .006, false);
        app.tick(1.f / 60);
        app.buildDrawList(frame, renderer);
        return renderer.renderIfChanged(frame);
    };
    auto settle = [&](auto ready) {
        int unchanged = 0;
        bool submitted = false;
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        while (std::chrono::steady_clock::now() < end) {
            const bool rendered = draw();
            submitted |= rendered;
            if (!submitted || rendered || !ready() || bar.hasActiveAnimation() || !renderer.canPauseDisplayLink())
                unchanged = 0;
            else if (++unchanged == 2)
                return true;
        }
        return false;
    };
    auto fail = [](const char* reason) { std::cerr << reason << '\n'; return 1; };
    app.navigateActiveTab("file://" + page.string());
    if (!settle([&] {
        return app.activeWebFrameWidth() > 0 && bar.tabs[bar.selected].title == "Loaded";
    })) return fail("Static page kept redrawing");

    auto move = InputEvent::signal(InputEvent::MouseMove);
    move.x = 470;
    move.y = 520;
    app.onInput(move);
    if (draw()) return fail("Moving over empty page space repainted resting glass");

    app.executeActiveTabJs("document.body.style.background='#257adc';document.title='Updated'");
    if (!settle([&] { return bar.tabs[bar.selected].title == "Updated"; }))
        return fail("Page update failed to render or settle");

    app.navigateActiveTab("safarium://start");
    if (!settle([&] { return bar.tabs[bar.selected].address.empty(); }))
        return fail("Start Page kept redrawing");
    return 0;
}

static int exerciseProgressBarStability(SafariumApp& app, Renderer& renderer) {
    auto fail = [](const char* msg) { std::cerr << "[PROGRESS FAIL] " << msg << '\n'; return 1; };
#ifdef _WIN32
    (void)app; (void)renderer;
    return 0;
#else
    int listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd < 0) return fail("socket() failed");
    int yes = 1;
    ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(listenFd, 32) != 0) {
        ::close(listenFd);
        return fail("bind/listen failed");
    }
    socklen_t addrLen = sizeof(addr);
    if (::getsockname(listenFd, reinterpret_cast<sockaddr*>(&addr), &addrLen) != 0) {
        ::close(listenFd);
        return fail("getsockname failed");
    }
    const int port = ntohs(addr.sin_port);
    std::atomic<bool> stopServer{false};
    std::atomic<int> specRequests{0};
    std::atomic<int> inFlightIframe1{0};
    std::atomic<bool> releaseIframe1{false};
    std::atomic<int> inFlightIframeAfterHash{0};
    std::atomic<bool> releaseIframeAfterHash{false};
    std::atomic<bool> releaseSpec{false};
    std::atomic<int> inFlightSlowPage{0};
    std::atomic<bool> releaseSlowPage{false};

    auto waitGate = [&](std::atomic<bool>& gate) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        while (!stopServer.load(std::memory_order_acquire) &&
               !gate.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };

    std::thread serverThread([listenFd, port, &stopServer, &specRequests,
                              &inFlightIframe1, &releaseIframe1,
                              &inFlightIframeAfterHash, &releaseIframeAfterHash,
                              &releaseSpec, &inFlightSlowPage, &releaseSlowPage, waitGate]() {
        while (!stopServer.load(std::memory_order_acquire)) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(listenFd, &rfds);
            timeval tv{0, 50000};
            if (::select(listenFd + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;
            int clientFd = ::accept(listenFd, nullptr, nullptr);
            if (clientFd < 0) continue;
            std::thread([clientFd, port, &specRequests,
                         &inFlightIframe1, &releaseIframe1,
                         &inFlightIframeAfterHash, &releaseIframeAfterHash,
                         &releaseSpec, &inFlightSlowPage, &releaseSlowPage, waitGate]() {
                char buf[4096];
                ssize_t n = ::recv(clientFd, buf, sizeof(buf) - 1, 0);
                std::string req = (n > 0) ? std::string(buf, static_cast<size_t>(n)) : std::string{};
                std::string path = "/";
                if (auto sp1 = req.find(' '); sp1 != std::string::npos) {
                    if (auto sp2 = req.find(' ', sp1 + 1); sp2 != std::string::npos) {
                        path = req.substr(sp1 + 1, sp2 - sp1 - 1);
                    }
                }
                std::string lowerReq = req;
                for (char& c : lowerReq) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                if (lowerReq.find("sec-purpose:") != std::string::npos) {
                    specRequests.fetch_add(1, std::memory_order_relaxed);
                }
                std::string body;
                std::string extraHeaders;
                if (path.starts_with("/main")) {
                    body = "<!doctype html><html><head><title>MainReady</title></head>"
                           "<body style='height:3000px;margin:0;padding:24px'>"
                           "<a id='specLink' href='/spec-target'>Spec Link</a> "
                           "<a id='hashLink' href='#sec2'>Hash Link</a> "
                           "<a id='realLink' href='/slow-page'>Slow Link</a>"
                           "<div id='sec2' style='margin-top:1200px'>Section 2</div>"
                           "</body></html>";
                } else if (path.starts_with("/media?")) {
                    const bool fromComment = lowerReq.find("\r\nreferer: http://127.0.0.1:" +
                        std::to_string(port) + "/\r\n") != std::string::npos;
                    body = fromComment ? "<title>MediaViewer</title>" : "<title>MissingSource</title>";
                } else if (path.starts_with("/slow-iframe")) {
                    const bool afterHash = path.find("after-hash") != std::string::npos;
                    if (afterHash) {
                        inFlightIframeAfterHash.fetch_add(1, std::memory_order_release);
                        waitGate(releaseIframeAfterHash);
                    } else {
                        inFlightIframe1.fetch_add(1, std::memory_order_release);
                        waitGate(releaseIframe1);
                    }
                    body = std::string("<!doctype html><html><body><script>parent.document.title='") +
                           (afterHash ? "IframeAfterHash" : "IframeDone") + "';</script></body></html>";
                } else if (path.starts_with("/spec-")) {
                    waitGate(releaseSpec);
                    extraHeaders = "Supports-Loading-Mode: credentialed-prerender\r\n";
                    body = "<!doctype html><html><head><title>SpecTarget</title></head><body>Spec</body></html>";
                } else if (path.starts_with("/slow-page")) {
                    inFlightSlowPage.fetch_add(1, std::memory_order_release);
                    waitGate(releaseSlowPage);
                    body = "<!doctype html><html><head><title>SlowPageReady</title></head><body>Loaded</body></html>";
                } else {
                    body = "<!doctype html><title>Other</title>";
                }
                std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n" +
                                   extraHeaders +
                                   "Content-Length: " + std::to_string(body.size()) +
                                   "\r\nConnection: close\r\n\r\n" + body;
                (void)::send(clientFd, resp.data(), resp.size(), 0);
                ::close(clientFd);
            }).detach();
        }
    });
    struct ServerGuard {
        int fd;
        std::atomic<bool>& stop;
        std::thread& th;
        ~ServerGuard() {
            stop.store(true, std::memory_order_release);
            ::close(fd);
            if (th.joinable()) th.join();
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
        }
    } guard{listenFd, stopServer, serverThread};

    app.setViewport(1200, 800);
    auto& bar = app.toolbar();
    const std::string base = "http://127.0.0.1:" + std::to_string(port);
    auto pumpOne = [&]() {
        app.tick(1.f / 60.f);
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.003, false);
        DrawList dl;
        app.buildDrawList(dl, renderer);
        std::this_thread::sleep_for(std::chrono::milliseconds(6));
    };
    auto waitUntil = [&](auto pred, int timeoutMs = 8000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            pumpOne();
            if (pred()) return true;
        }
        return false;
    };

    // 1. Navigate to /main and wait until loading & progress bar fade completely settle.
    app.navigateActiveTab(base + "/main");
    if (!waitUntil([&] {
            return bar.tabs[bar.selected].title == "MainReady" &&
                   !app.isActiveWebLoading() &&
                   bar.loadingProgressOpacity() <= 0.001f;
        })) {
        return fail("Initial /main load did not settle cleanly");
    }

    // 2. Small mouse movements + slow dynamic child <iframe> held open across 30 frames (0.50s > 0.14s grace)
    //    MUST NOT set isActiveWebLoading() or show any progress bar opacity.
    app.executeActiveTabJs(
        "(()=>{const f=document.createElement('iframe');f.src='/slow-iframe?1';document.body.appendChild(f);})()");
    if (!waitUntil([&] { return inFlightIframe1.load(std::memory_order_acquire) > 0; })) {
        return fail("Child <iframe> request never reached loopback server");
    }
    for (int i = 0; i < 30; ++i) {
        InputEvent mv = InputEvent::signal(InputEvent::MouseMove);
        mv.x = 180.f + float((i * 7) % 120);
        mv.y = 160.f + float((i * 5) % 90);
        app.onInput(mv);
        pumpOne();
        if (app.isActiveWebLoading() || bar.loadingProgressOpacity() > 0.001f) {
            return fail("Dynamic child <iframe> + mouse movement triggered address-bar loading progress!");
        }
    }
    releaseIframe1.store(true, std::memory_order_release);
    if (!waitUntil([&] {
            if (app.isActiveWebLoading() || bar.loadingProgressOpacity() > 0.001f) return false;
            return bar.tabs[bar.selected].title == "IframeDone";
        })) {
        return fail("Slow child <iframe> completion failed or flashed progress bar");
    }
    for (int i = 0; i < 15; ++i) {
        pumpOne();
        if (app.isActiveWebLoading() || bar.loadingProgressOpacity() > 0.001f) {
            return fail("Post-iframe settle triggered spurious progress bar");
        }
    }

    // 3. Speculation Rules prefetch + prerender + link hover MUST NOT trigger progress bar or hijack address.
    app.executeActiveTabJs(
        "(()=>{const s=document.createElement('script');s.type='speculationrules';"
        "s.textContent=JSON.stringify({prerender:[{urls:['/spec-target'],eagerness:'immediate'}],"
        "prefetch:[{urls:['/spec-prefetch'],eagerness:'immediate'}]});"
        "document.head.appendChild(s);})()");
    (void)waitUntil([&] { return specRequests.load(std::memory_order_relaxed) > 0; }, 1200);
    for (int i = 0; i < 30; ++i) {
        InputEvent mv = InputEvent::signal(InputEvent::MouseMove);
        mv.x = 42.f + float(i % 12);
        mv.y = 92.f;
        app.onInput(mv);
        pumpOne();
        if (app.isActiveWebLoading() || bar.loadingProgressOpacity() > 0.001f) {
            return fail("Speculation Rules prefetch/prerender triggered address-bar loading progress!");
        }
        if (!bar.tabs[bar.selected].address.starts_with(base + "/main")) {
            return fail("Speculation Rules prerender hijacked visible primary address!");
        }
    }
    releaseSpec.store(true, std::memory_order_release);
    for (int i = 0; i < 20; ++i) {
        pumpOne();
        if (app.isActiveWebLoading() || bar.loadingProgressOpacity() > 0.001f) {
            return fail("Completed Speculation Rules prerender triggered progress bar!");
        }
        if (!bar.tabs[bar.selected].address.starts_with(base + "/main")) {
            return fail("Completed Speculation Rules prerender changed visible primary address!");
        }
    }

    // 4. Same-document #fragment click, pushState, and navigateActiveTab(#anchor) followed by a slow child <iframe>
    //    MUST NOT leave pendingMainFrameNavigation armed or trigger the progress bar.
    app.executeActiveTabJs(
        "(()=>{document.getElementById('hashLink').click();"
        "history.pushState({}, '', '/main?view=2');"
        "history.replaceState({}, '', '/main?view=3');})()");
    for (int i = 0; i < 12; ++i) {
        pumpOne();
        if (app.isActiveWebLoading() || bar.loadingProgressOpacity() > 0.001f) {
            return fail("Same-document hash/pushState navigation triggered progress bar!");
        }
    }
    app.navigateActiveTab(base + "/main?view=3#sec2");
    for (int i = 0; i < 12; ++i) {
        pumpOne();
        if (app.isActiveWebLoading() || bar.loadingProgressOpacity() > 0.001f) {
            return fail("Browser-initiated same-document #fragment navigation triggered progress bar!");
        }
    }
    app.executeActiveTabJs(
        "(()=>{const f=document.createElement('iframe');f.src='/slow-iframe?after-hash=1';document.body.appendChild(f);})()");
    if (!waitUntil([&] { return inFlightIframeAfterHash.load(std::memory_order_acquire) > 0; })) {
        return fail("Post-hash child <iframe> request never reached loopback server");
    }
    for (int i = 0; i < 30; ++i) {
        pumpOne();
        if (app.isActiveWebLoading() || bar.loadingProgressOpacity() > 0.001f) {
            return fail("Subframe load after #fragment jump triggered progress bar (stale pendingMainFrameNavigation)!");
        }
    }
    releaseIframeAfterHash.store(true, std::memory_order_release);
    if (!waitUntil([&] {
            if (app.isActiveWebLoading() || bar.loadingProgressOpacity() > 0.001f) return false;
            return bar.tabs[bar.selected].title == "IframeAfterHash";
        })) {
        return fail("Post-hash child <iframe> never completed cleanly");
    }

    // 5. Real renderer-initiated top-level <a href='/slow-page'> click MUST light up the progress bar during slow TTFB
    //    and fade cleanly back to 0 once loaded.
    app.executeActiveTabJs("document.getElementById('realLink').click();");
    if (!waitUntil([&] { return inFlightSlowPage.load(std::memory_order_acquire) > 0; })) {
        return fail("Real top-level /slow-page navigation never reached loopback server");
    }
    bool sawLoading = false;
    float peakOpacity = 0.f;
    for (int i = 0; i < 30; ++i) {
        pumpOne();
        if (app.isActiveWebLoading()) sawLoading = true;
        peakOpacity = std::max(peakOpacity, bar.loadingProgressOpacity());
    }
    releaseSlowPage.store(true, std::memory_order_release);
    bool slowPageLoaded = waitUntil([&] {
        if (app.isActiveWebLoading()) sawLoading = true;
        peakOpacity = std::max(peakOpacity, bar.loadingProgressOpacity());
        return bar.tabs[bar.selected].title == "SlowPageReady" &&
               !app.isActiveWebLoading() &&
               bar.loadingProgressOpacity() <= 0.001f;
    });
    if (!slowPageLoaded) return fail("Real top-level link navigation to /slow-page did not complete cleanly");
    if (!sawLoading || peakOpacity < 0.90f) {
        std::cerr << "[PROGRESS] sawLoading=" << sawLoading << " peakOpacity=" << peakOpacity << '\n';
        return fail("Real top-level link navigation to slow-TTFB server did not show progress bar!");
    }
    // A target=_blank image must arrive with its opener on the initial request only.
    Json click;
    click["expression"] = "const a=document.createElement('a');a.href='/media?url=image';"
                          "a.target='_blank';document.body.append(a);a.click()";
    click["userGesture"] = true;
    app.activeWebSlotForTesting().tab->requestPageInfo("Runtime.evaluate", click, [](Json) {});
    if (!waitUntil([&] { return bar.tabs.size() == 2 && bar.tabs[1].title == "MediaViewer"; }))
        return fail("The media viewer did not receive the original page referrer");
    if (bar.tabs[0].address != base + "/slow-page") return fail("Image click navigated the source tab");
    app.openBackgroundTab(base + "/media?url=image", false);
    if (!waitUntil([&] { return bar.tabs.size() == 3 && bar.tabs[2].title == "MissingSource"; }))
        return fail("Direct navigation inherited another tab's referrer");
    std::cout << "[PROGRESS PASS] specRequests=" << specRequests.load() << " peakOpacity=" << peakOpacity << '\n';
    return 0;
#endif
}

static int exerciseDropProbe(SafariumApp& app, Renderer& renderer, const std::string& probeDir) {
    auto& bar = app.toolbar();
    auto pump = [&](int ms) {
        auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            app.tick(1.f / 60.f);
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    };
    auto draw = [&]() {
        DrawList dl;
        app.buildDrawList(dl, renderer);
        return dl;
    };

    // 1. Toolbar drop on Start Page (check whether it opens in a background tab without switching!)
    std::string startFile = probeDir + "/test.png";
    DragData d1;
    d1.isFile = true;
    d1.filePaths = {startFile};
    d1.url = "file://" + startFile;
    DragEvent evToolbar{};
    evToolbar.x = 400;
    evToolbar.y = 20;
    evToolbar.allowedOps = DragOperation::Copy;
    uint32_t op1 = app.onDragEntered(evToolbar, d1);
    bool perf1 = app.onDragPerformed(evToolbar, d1);
    pump(150);
    std::cout << "[PROBE] toolbar drop on StartPage: op=" << op1 << " perf=" << perf1
              << " tabs=" << bar.tabs.size() << " selected=" << bar.selected
              << " tab0=" << (bar.tabs.empty() ? "" : bar.tabs[0].address)
              << " tab1=" << (bar.tabs.size() > 1 ? bar.tabs[1].address : "")
              << " dl=" << bar.downloads.entries.size() << "\n";

    // 2. Navigate tab 0 to local HTML, then drop single file onto toolbar WITHOUT cmd
    app.navigateActiveTab("file://" + probeDir + "/test.html");
    pump(600);
    size_t tabsBefore = bar.tabs.size();
    int selBefore = bar.selected;
    std::string addrBefore = bar.tabs[selBefore].address;
    DragData d2;
    d2.isFile = true;
    d2.filePaths = {probeDir + "/test.txt"};
    d2.url = "file://" + probeDir + "/test.txt";
    app.onDragEntered(evToolbar, d2);
    app.onDragPerformed(evToolbar, d2);
    pump(200);
    std::cout << "[PROBE] toolbar drop on web tab: tabs " << tabsBefore << "->" << bar.tabs.size()
              << " sel " << selBefore << "->" << bar.selected
              << " activeAddrChanged=" << (bar.tabs[bar.selected].address != addrBefore)
              << " newTitle='" << (bar.tabs.size() > tabsBefore ? bar.tabs[selBefore + 1].title : "") << "'\n";

    // 3. Test dropping multiple files onto toolbar
    tabsBefore = bar.tabs.size();
    DragData dMulti;
    dMulti.isFile = true;
    dMulti.filePaths = {probeDir + "/test.png", probeDir + "/test.pdf"};
    dMulti.url = "file://" + probeDir + "/test.png";
    app.onDragEntered(evToolbar, dMulti);
    app.onDragPerformed(evToolbar, dMulti);
    pump(200);
    std::cout << "[PROBE] multi toolbar drop (2 files): tabs " << tabsBefore << "->" << bar.tabs.size() << "\n";

    // 4. Test dropping each image/video/document onto the webpage itself (webBounds)
    app.navigateActiveTab("file://" + probeDir + "/test.html");
    pump(400);
    std::vector<std::string> files = {
        "test.png", "test.jpg", "test.gif", "test.bmp", "test.svg", "test.tiff", "test.heic",
        "test.mp4", "test.mov", "test.m4v", "test.webm", "test.mkv",
        "test.pdf", "test.txt", "test.md", "test.html", "test.xml", "test.json", "test.csv"
    };
    for (const auto& name : files) {
        std::string full = probeDir + "/" + name;
        size_t dlBefore = bar.downloads.entries.size();
        std::string url = "file://" + full;
        app.navigateActiveTab("file://" + probeDir + "/test.html");
        pump(250);
        app.navigateActiveTab(url);
        pump(700);
        draw();
        size_t dlAfter = bar.downloads.entries.size();
        bool loaded = (bar.tabs[bar.selected].address == url);
        std::cout << "[FILE] " << name
                  << " downloaded=" << (dlAfter > dlBefore ? 1 : 0)
                  << " hasFrame=" << app.hasActiveWebFrame()
                  << " stdDev=" << app.activeWebFrameStdDev()
                  << " loadedAddr=" << loaded
                  << " addr='" << bar.tabs[bar.selected].address << "'"
                  << " title='" << bar.tabs[bar.selected].title << "'\n";
    }

    // 5. Verify NotifyPanel textbox, Day dropdown pill, and close animation completes (never stuck!)
    NotifyMeStore nStore;
    NotifyPanel nPanel;
    double now = 100.0;
    nPanel.open("https://example.com/product", nStore, now);
    auto makeCtx = [&](float t) {
        ElementContext ctx;
        ctx.vpW = 1200; ctx.vpH = 800; ctx.time = t; ctx.windowActive = true; ctx.darkMode = false;
        return ctx;
    };
    DrawList dlOpen;
    nPanel.draw(makeCtx(1.0f), dlOpen, renderer, makeThemeColors(false));
    // Click Edit to expand Frequency / Day dropdown
    auto click = [&](float x, float y) {
        InputEvent md = InputEvent::signal(InputEvent::MouseDown); md.x = x; md.y = y; nPanel.input(md, now);
        InputEvent mu = InputEvent::signal(InputEvent::MouseUp); mu.x = x; mu.y = y; nPanel.input(mu, now);
    };
    float editX = 0, editY = 0;
    for (const auto& t : dlOpen.texts) if (t.text == "Edit") { editX = t.x + 12; editY = t.y; }
    if (editX > 0) click(editX, editY);
    DrawList dlExpanded;
    nPanel.draw(makeCtx(1.3f), dlExpanded, renderer, makeThemeColors(false));
    bool foundDayPill = false;
    for (const auto& t : dlExpanded.texts) {
        if (t.text == "Day") {
            for (const auto& rc : dlExpanded.uiOverlayRects) {
                if (rc.x <= t.x && rc.x + rc.w >= t.x && rc.y <= t.y && rc.y + rc.h >= t.y &&
                    rc.w >= 40 && rc.w <= 120 && rc.h >= 20 && rc.h <= 32 &&
                    rc.radius >= 6.f && rc.fillColor.w > 0.04f && rc.fillColor.x < 0.5f) {
                    foundDayPill = true;
                }
            }
        }
    }
    if (const char* capPath = std::getenv("SAFARIUM_NOTIFY_PANEL_CAPTURE"); capPath && *capPath) {
        renderer.captureNextFrameToPNG(capPath);
        renderer.renderImmediate(dlExpanded, true);
    }
    nPanel.dismiss();
    DrawList dlMidClose, dlAfterClose;
    nPanel.draw(makeCtx(1.40f), dlMidClose, renderer, makeThemeColors(false));
    nPanel.draw(makeCtx(1.65f), dlAfterClose, renderer, makeThemeColors(false));
    std::cout << "[NOTIFY] expanded=" << (editX > 0 ? 1 : 0)
              << " dayPillVisible=" << foundDayPill
              << " midCloseRects=" << dlMidClose.uiOverlayRects.size()
              << " afterCloseRects=" << dlAfterClose.uiOverlayRects.size() << "\n";

    // 6. Verify TextArea focus ring contraction animation matches SafariFocusRingOverlayView
    TextArea ta;
    ta.overlay = true;
    ta.frame = {100, 100, 260, 36};
    ta.config.cornerRadius = -1.f;
    ta.config.borderWidth = 0.f;
    ta.config.focusBorderWidth = 0.9f;
    ta.config.focusHaloWidth = 3.0f;
    ta.config.focusHaloColor = Vec4::rgba(0.35f, 0.64f, 0.98f, 0.55f);
    ta.config.fillColor = Vec4::rgba(0.f, 0.f, 0.f, 0.045f);
    ta.blur();
    DrawList ta0, ta1, ta2, ta3;
    ta.draw(makeCtx(1.00f), ta0, renderer);
    ta.focus();
    ta.draw(makeCtx(1.03f), ta1, renderer);
    ta.draw(makeCtx(1.20f), ta2, renderer);
    ta.blur();
    ta.draw(makeCtx(1.36f), ta3, renderer);
    float wAt30ms = ta1.uiOverlayRects.size() >= 2 ? ta1.uiOverlayRects[0].w : -1.f;
    float wAt200ms = ta2.uiOverlayRects.size() >= 2 ? ta2.uiOverlayRects[0].w : -1.f;
    float alphaAt30ms = ta1.uiOverlayRects.size() >= 2 ? ta1.uiOverlayRects[0].borderColor.w : -1.f;
    float alphaAt200ms = ta2.uiOverlayRects.size() >= 2 ? ta2.uiOverlayRects[0].borderColor.w : -1.f;
    std::cout << "[TEXTAREA_ANIM] w30ms=" << wAt30ms << " w200ms=" << wAt200ms
              << " a30ms=" << alphaAt30ms << " a200ms=" << alphaAt200ms
              << " afterBlurRects=" << ta3.uiOverlayRects.size()
              << " contract=" << (wAt30ms > wAt200ms && alphaAt30ms > 0.f && alphaAt30ms < alphaAt200ms && ta3.uiOverlayRects.size() == 1) << "\n";
    return 0;
}

static bool exerciseContentDrops(const fs::path& dir) {
    auto fail = [](const char* message) { std::cerr << "Content drop: " << message << '\n'; return false; };
    for (std::string layout : {"compact", "separate", "vertical"}) for (bool reduced : {false, true}) {
        SafariumApp app;
        auto& bar = app.toolbar();
        app.settingsStore().data().tabLayout = layout;
        app.setReducedMotion(reduced);
        app.setViewport(1200, 800);
        bar.newTab();
        auto settle = [&] { for (int i = 0; i < 35; ++i) app.tick(.016f); };
        settle();
        auto drop = [&](Vec2 point, const DragData& data) {
            DragEvent e{};
            e.x = point.x; e.y = point.y;
            return app.onDragEntered(e, data) != DragOperation::None && app.onDragPerformed(e, data);
        };
        DragData words;
        words.isFragment = true;
        words.text = "Selected café words";
        if (!drop(bar.tabRect(bar.selected).center(), words) || !bar.editing() ||
            bar.addressEditorText() != words.text || bar.selected != 1 || bar.tabs.size() != 2 ||
            !bar.tabs[1].address.empty()) return fail("Plain text must be editable before navigation");
        DragData link;
        link.isLink = true;
        link.url = "https://example.test/target?x=1#anchor";
        const Vec2 first = layout == "vertical" ? Vec2{26, 78} :
            layout == "separate" ? bar.separateTabRect(0).center() : bar.tabRect(0).center();
        const auto visible = app.activeWebSlotForTesting().slotId;
        DragEvent hover{};
        hover.x = first.x;
        hover.y = first.y;
        app.onDragEntered(hover, link);
        for (int frame = 0; frame < 90; ++frame) {
            app.onDragUpdated(hover, link);
            app.tick(.016f);
            if (bar.selected != 1 || app.activeWebSlotForTesting().slotId != visible)
                return fail("Hovering a link over an inactive tab selected it");
        }
        app.onDragExited();
        if (!bar.tabs[0].address.empty() || bar.selected != 1) return fail("Cancelled drag navigated a tab");
        bar.focusAddress();
        if (!drop(first, link) || bar.selected != 1 || bar.tabs.size() != 2 ||
            app.activeWebSlotForTesting().slotId != visible || !bar.editing() ||
            bar.tabs[0].address != link.url || !bar.tabs[1].address.empty())
            return fail("A link must load in the inactive tab without taking selection or address focus");
        settle();
        DragData text;
        text.text = "  https://example.test/address  ";
        if (!drop(first, text) || bar.selected != 1 || app.activeWebSlotForTesting().slotId != visible ||
            bar.tabs[0].address != "https://example.test/address" || !bar.tabs[1].address.empty())
            return fail("Text URL selected the drop target or navigated the visible page");
        app.selectTab(0);
        settle();
        text.text = "https://example.test/active";
        if (!drop(bar.tabRect(0).center(), text) || bar.tabs.size() != 2 ||
            bar.tabs[0].address != text.text)
            return fail("Address pill did not reuse the tab");
        if (!drop({1, 2}, link) || bar.tabs.size() != 3 || bar.selected != 0 ||
            bar.tabs[1].address != link.url || bar.tabs[0].address != text.text)
            return fail("Empty toolbar space must add a background tab");
        app.selectTab(2);
        settle();
        DragData files;
        files.isFile = true;
        files.filePaths = {(dir / "one #1.html").string(), (dir / "two.html").string(), (dir / "three.html").string()};
        if (!drop({580, 400}, files) || bar.tabs.size() != 5 || bar.selected != 2 ||
            !bar.tabs[2].address.ends_with("/one%20%231.html") ||
            !bar.tabs[3].address.ends_with("/two.html") || !bar.tabs[4].address.ends_with("/three.html"))
            return fail("Start Page did not open the first file and preserve the order of the rest");
        app.openHistoryPage();
        if (!drop({580, 400}, link) || bar.selected != 2 || bar.tabs.size() != 5 || bar.tabs[2].address != link.url)
            return fail("History drop did not reuse the current tab");
        app.setTabOverviewOpen(true, true);
        if (drop({580, 400}, link) || app.onDragPerformed(DragEvent{}, link) || bar.tabs.size() != 5)
            return fail("Ignored a blocked drop destination");
        app.setTabOverviewOpen(false, true);
        settle();
        const Vec2 inactive = layout == "vertical" ? Vec2{26, 78} :
            layout == "separate" ? bar.separateTabRect(0).center() : bar.tabRect(0).center();
        if (!drop(inactive, files)) return fail("Inactive tab refused multiple files");
        settle();
        if (bar.tabs.size() != 7 || bar.selected != 4 || app.activeWebSlotForTesting().slotId != visible ||
            bar.tabs[bar.selected].address != link.url || !bar.tabs[0].address.ends_with("/one%20%231.html") ||
            !bar.tabs[1].address.ends_with("/two.html") || !bar.tabs[2].address.ends_with("/three.html"))
            return fail("Files dropped to the left of the active tab lost order or changed selection");
        const auto beforeCommand = bar.tabs[0].address;
        DragEvent command{};
        command.cmd = true;
        command.x = inactive.x;
        command.y = inactive.y;
        app.settingsStore().data().activateNewTabs = true;
        if (!app.onDragEntered(command, link) || !app.onDragPerformed(command, link) || bar.tabs.size() != 8 ||
            app.activeWebSlotForTesting().slotId != visible || bar.tabs[0].address != beforeCommand)
            return fail("Command-drop on an inactive tab changed the selection or replaced that tab");
    }
    return true;
}

static bool exerciseToolbarDrags(const fs::path& dir) {
    auto profile = std::make_shared<BrowserProfile>();
    for (std::string id : {"first", "second"}) {
        fs::create_directory(dir / id);
        std::ofstream(dir / id / "manifest.json") << R"({"manifest_version":3,"name":"Fixture","version":"1.0","action":{}})";
        if (!profile->extensions.registerInstalled(id, (dir / id).string()) ||
            !profile->extensions.setAllowInPrivate(id, true)) return false;
    }
    SafariumApp normal(false, profile), incognito(true, profile);
    normal.setViewport(1200, 800);
    incognito.setViewport(1200, 800);
    auto& bar = normal.toolbar();
    auto& other = incognito.toolbar();
    if (bar.extensions.buttons.size() != 2 || other.extensions.buttons.size() != 2 ||
        bar.customization == other.customization) return false;
    auto pointer = [&](InputEvent::Type type, Vec2 pos) {
        auto event = InputEvent::signal(type);
        event.x = pos.x;
        event.y = pos.y;
        event.cmd = type == InputEvent::MouseDown;
        normal.onInput(event);
    };
    const auto start = bar.extensions.cell(0).center();
    const auto end = bar.extensions.cell(1).center() + Vec2{6, 0};
    const auto id = normal.toolbarExtensionForSlot(0)->id;
    pointer(InputEvent::MouseDown, start);
    pointer(InputEvent::MouseMove, end);
    if (!bar.extensions.buttons[1].placeholder || !profile->settings.data().extensionToolbar.order.empty()) return false;
    const float displacement = bar.extensions.buttons[0].movement.offset().x;
    bar.tick(.09f);
    if (displacement <= 0 || bar.extensions.buttons[0].movement.offset().x >= displacement ||
        bar.extensions.buttons[0].movement.offset().x <= 0) return false;
    normal.onInput(InputEvent::signal(InputEvent::Cancel));
    if (bar.extensions.buttons[1].placeholder || normal.toolbarExtensionForSlot(0)->id != id) return false;
    // Cancelling rebuilds the toolbar. Target the current cells for the next drag.
    const auto retryEnd = bar.extensions.cell(1).center() + Vec2{6, 0};
    pointer(InputEvent::MouseDown, bar.extensions.cell(0).center());
    pointer(InputEvent::MouseMove, retryEnd);
    pointer(InputEvent::MouseUp, retryEnd);
    if (normal.toolbarExtensionForSlot(1)->id != id || incognito.toolbarExtensionForSlot(0)->id != id) return false;
    bar.tick(.20f);
    if (bar.extensions.buttons[1].movement.offset().lenSq() > .01f) return false;
    pointer(InputEvent::MouseDown, bar.extensions.cell(1).center());
    pointer(InputEvent::MouseMove, {800, 26});
    pointer(InputEvent::MouseUp, {800, 26});
    if (profile->settings.data().extensionToolbar.zones[id] != "rightOfAddressBar") return false;
    pointer(InputEvent::MouseDown, bar.extensions.cell(1).center());
    pointer(InputEvent::MouseMove, {800, 200});
    std::this_thread::sleep_for(std::chrono::milliseconds(240));
    pointer(InputEvent::MouseUp, {800, 200});
    BrowserSettingsStore saved;
    if (!(bar.extensions.buttons.size() == 1 && other.extensions.buttons.size() == 2 &&
          saved.data().extensionToolbar.hidden == std::vector<std::string>{id} &&
          saved.data().privateExtensionToolbar.hidden.empty() && saved.data().privateExtensionToolbar.order.empty()))
        return false;

#ifdef __APPLE__
    // Single-tab drag: source window must stay hidden when its detached preview
    // fades out over another window's tab bar and when leaving it, then restore on Escape.
    const int ghostRc = runMacWindowTest([]() -> int {
        const uintptr_t winA = createMacOffscreenTestWindow(900, 600);
        if (!winA) return 1;
        int rc = 1;
        {
            auto dragProfile = std::make_shared<BrowserProfile>();
            dragProfile->nativeLifecycle = true;
            SafariumApp source(false, dragProfile);
            source.setViewport(900, 600);
            lg::detail::WindowAccess::attachWindowManagement(
                source,
                [](float, float, lg::WindowResizeOptions) { return false; },
                [winA](const std::string& title) { setMacOffscreenTestWindowTitle(winA, title); },
                [](bool) {});
            source.tick(1.f / 60.f);
            if (source.nativeWindowHandleForTesting() != winA) {
                destroyMacOffscreenTestWindow(winA);
                return 1;
            }
            rc = runHeadlessSession(source, 2, [&](Renderer& renderer) {
                source.onInput(InputEvent::signal(InputEvent::FocusGained));
                auto renderWithPopup = [&] {
                    DrawList frame, popup;
                    frame.popupTarget = &popup;
                    source.buildDrawList(frame, renderer);
                    return popup;
                };
                renderWithPopup();
                const lg::Rect pill = source.toolbar().tabRect(0);
                auto send = [&](InputEvent::Type type, Vec2 pt) {
                    auto ev = InputEvent::signal(type);
                    ev.x = pt.x;
                    ev.y = pt.y;
                    source.onInput(ev);
                };
                send(InputEvent::MouseDown, pill.center());
                send(InputEvent::MouseMove, {pill.center().x, pill.center().y + 120.f});
                if (!source.toolbar().dragDetached()) {
                    std::cerr << "Single-tab drag did not detach\n";
                    return 1;
                }
                for (int i = 0; i < 12; ++i) {
                    renderWithPopup();
                    source.tick(1.f / 60.f);
                }
                if (queryMacTestWindowMetrics(winA).alpha > 0.01f) {
                    std::cerr << "Single-tab source window did not fade out: alpha="
                              << queryMacTestWindowMetrics(winA).alpha << "\n";
                    return 1;
                }

                // Hide the source's floating pill as happens after 120 ms over another
                // window's tab bar so buildDrawList emits no popupFrame; the source
                // window must remain invisible instead of fading back in.
                for (int i = 0; i < 20; ++i) {
                    source.toolbar().setExternalDropHidden(true);
                    source.toolbar().tick(0.20f);
                    const auto popup = renderWithPopup();
                    if (popup.popupFrame.w > 0.f) {
                        std::cerr << "Floating drag pill stayed visible after hide morph\n";
                        return 1;
                    }
                    source.tick(1.f / 60.f);
                    if (queryMacTestWindowMetrics(winA).alpha > 0.01f) {
                        std::cerr << "Single-tab window reappeared while hidden over target: alpha="
                                  << queryMacTestWindowMetrics(winA).alpha << "\n";
                        return 1;
                    }
                }

                // Leaving the target tab bar back to empty desktop must not flash the window.
                source.toolbar().setExternalDropHidden(false);
                for (int i = 0; i < 3; ++i) {
                    source.tick(1.f / 60.f);
                    renderWithPopup();
                    if (queryMacTestWindowMetrics(winA).alpha > 0.01f) {
                        std::cerr << "Single-tab window flashed when leaving target tab bar\n";
                        return 1;
                    }
                }

                // Cancelling with Escape must restore the source window cleanly to full opacity.
                auto esc = InputEvent::signal(InputEvent::KeyDown);
                esc.keyCode = KeyCode::Escape;
                source.onInput(esc);
                for (int i = 0; i < 20; ++i) {
                    source.tick(1.f / 60.f);
                    renderWithPopup();
                }
                if (queryMacTestWindowMetrics(winA).alpha < 0.99f) {
                    std::cerr << "Single-tab window did not restore after Escape: alpha="
                              << queryMacTestWindowMetrics(winA).alpha << "\n";
                    return 1;
                }
                return 0;
            });
        }
        destroyMacOffscreenTestWindow(winA);
        return rc;
    });
    if (ghostRc != 0) return false;
#endif
    return true;
}

static int exerciseDevTools(SafariumApp& app, const fs::path& page, Renderer& renderer) {
    auto& bar = app.toolbar();
    app.setViewport(1200, 800);
    app.settingsStore().data().devSeparateDevTools = true;
    const auto url = "file://" + page.string();
    auto wait = [&](auto condition) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
        while (std::chrono::steady_clock::now() < deadline) {
            app.tick(1.f / 60);
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, .003, false);
            DrawList frame;
            app.buildDrawList(frame, renderer);
            if (condition()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(12));
        }
        return false;
    };
    auto fail = [](const char* message) { std::cerr << message << '\n'; return 1; };
    app.navigateActiveTab(url);
    if (!wait([&] { return app.activeWebFrameWidth() > 0 && app.activeWebFrameStdDev() > 2; }))
        return fail("DevTools fixture page did not render");
    if (!app.openDevToolsForActiveTab())
        return fail("Opening DevTools failed");
    if (!wait([&] { return app.activeDevToolsReady(); }))
        return fail("DevTools frontend did not render");
    if (!app.openDevToolsForActiveTab() || bar.tabs.size() != 1 || bar.selected != 0)
        return fail("Existing inspector did not reactivate");
    const bool focusedShortcut = app.closeFocusedDevTools();
    if (!focusedShortcut) {
        std::cerr << "Headless inspector has no AppKit key focus; keyboard routing requires a foreground app.\n";
        app.closeDevToolsForActiveTab();
    }
    if (!wait([&] { return bar.tabs.size() == 1 && app.activeWebFrameWidth() > 0; }))
        return fail("Closing DevTools failed to restore page");
    if (!wait([&] { return app.openDevToolsForActiveTab(); }))
        return fail("DevTools could not reopen after closing");
    if (!wait([&] { return app.activeDevToolsReady(); }))
        return fail("Reopened DevTools frontend did not render");
    if (!app.openDevToolsForActiveTab())
        return fail("Reopened inspector did not reactivate");
    auto closeShortcut = InputEvent::signal(InputEvent::KeyDown);
    closeShortcut.cmd = true;
    closeShortcut.ch = 'w';
    if (focusedShortcut) app.onInput(closeShortcut);
    else app.closeDevToolsForActiveTab();
    if (!wait([&] { return !app.activeDevToolsReady() && bar.tabs.size() == 1 &&
                            bar.tabs[0].address == url && app.activeWebFrameWidth() > 0; }))
        return fail("Closing inspector did not preserve its page");
    return 0;
}

static bool exerciseParityRegressions() {
    auto fail = [](const char* msg) { std::cerr << "[PARITY FAIL] " << msg << '\n'; return false; };
    if (!exerciseBackgroundInsertion(false) || !exerciseBackgroundInsertion(true))
        return fail("Background insertion regression");
    if (!exerciseAddressBar())
        return fail("Address bar dispatch regression");

    auto runChecks = [&]() -> int {
        Renderer renderer;
        // 1. Incognito fullscreen auto-lock suppression, immediate teardown on system lock, title sync, and locked key filter.
        setenv("SAFARIUM_PRIVATE_LOCK_DELAY", "1", 1);
        {
            // Entering a new Incognito window opens on Start Page and puts the address bar into edit mode immediately.
            SafariumApp privEntry(true);
            privEntry.setViewport(1200, 800);
            privEntry.settingsStore().data().newWindowsOpenWith = "Homepage";
            privEntry.settingsStore().data().homepage = "https://example.com/";
            privEntry.openInitialTabs(false, "https://example.org/");
            if (!privEntry.toolbar().tabs.front().address.empty() || !privEntry.toolbar().editing())
                return (std::cerr << "New Incognito window did not open Start Page with address bar in edit mode!\n", 1);

            SafariumApp priv(true);
            priv.setViewport(1200, 800);
            priv.settingsStore().data().requireTouchIDForPrivate = true;
            if (priv.windowConfig().title != "Safarium — Private")
                return (std::cerr << "Unexpected initial private title: " << priv.windowConfig().title << '\n', 1);
            priv.navigateActiveTab("https://example.org/");
            priv.toolbar().tabs[0].title = "Example Title";
            priv.syncWindowTitle();
            if (priv.windowConfig().title != "Example Title — Private")
                return (std::cerr << "Unexpected page private title: " << priv.windowConfig().title << '\n', 1);

            // While web/video fullscreen is active, losing focus must NOT auto-lock after delay.
            priv.setWebFullscreen(true);
            if (!priv.hasActiveFullscreenVideoSession())
                return (std::cerr << "Expected active fullscreen session\n", 1);
            priv.onInput(InputEvent::signal(InputEvent::FocusLost));
            std::this_thread::sleep_for(std::chrono::milliseconds(1150));
            priv.tick(.016f);
            if (priv.isPrivateWindowLocked())
                return (std::cerr << "Private window auto-locked during active video fullscreen!\n", 1);

            // Exiting fullscreen while still unfocused must arm the auto-lock timer cleanly.
            priv.setWebFullscreen(false);
            std::this_thread::sleep_for(std::chrono::milliseconds(1150));
            priv.tick(.016f);
            if (!priv.isPrivateWindowLocked() || priv.windowConfig().title != "Private Browsing")
                return (std::cerr << "Private window did not auto-lock after fullscreen exit or set locked title!\n", 1);

            // Locked keyboard shortcuts: bare Cmd+W / Cmd+T / Cmd+L must NOT mutate tabs!
            const size_t tabCountBefore = priv.toolbar().tabs.size();
            for (char blocked : {'w', 't', 'l', 'r'}) {
                auto ev = InputEvent::signal(InputEvent::KeyDown);
#ifdef __APPLE__
                ev.cmd = true;
#else
                ev.ctrl = true;
#endif
                ev.ch = blocked;
                priv.onInput(ev);
            }
            if (priv.toolbar().tabs.size() != tabCountBefore || priv.toolbar().editing())
                return (std::cerr << "Blocked shortcut mutated tabs while private window was locked!\n", 1);

            // Locked custom traffic lights use bar_.lights (52pt toolbar alignment).
            priv.toolbar().lights.visible = true;
            DrawList lockDl;
            priv.buildDrawList(lockDl, renderer);
            if (priv.isEmptyTitlebar(26.f, 26.f) || !priv.isEmptyTitlebar(120.f, 26.f))
                return (std::cerr << "Locked titlebar hit-test did not align with bar_.lights (26, 26)!\n", 1);

            // System screen lock during active video fullscreen must immediately exit fullscreen and lock.
            SafariumApp privFs(true);
            privFs.setViewport(1200, 800);
            privFs.settingsStore().data().requireTouchIDForPrivate = true;
            privFs.navigateActiveTab("https://video.example/");
            privFs.setWebFullscreen(true);
            privFs.onSystemSessionEvent(SystemSessionEvent::ScreenLocked);
            if (!privFs.isPrivateWindowLocked() || privFs.hasActiveFullscreenVideoSession())
                return (std::cerr << "ScreenLocked did not tear down fullscreen video and lock private window!\n", 1);
        }
        unsetenv("SAFARIUM_PRIVATE_LOCK_DELAY");

        // 2. HDR follows the blue selection. Only Top Hit lights the entire label.
        for (bool goldenGate : {false, true}) {
            SafariumApp app(false);
            app.setViewport(1200, 800);
            app.setDisplayHeadroom(2.5f);
            auto& settings = app.settingsStore().data();
            settings.goldenGateSuggestionLayout = goldenGate;
            app.bookmarksStore().addBookmark("Lumen Top Hit", "https://lumen.example/", "Favorites");
            app.bookmarksStore().addBookmark("My Lumen Guide", "https://docs.example/lumen", "Favorites");
            app.onInput(InputEvent::signal(InputEvent::FocusGained));
            app.toolbar().focusAddress();
            auto typeEv = InputEvent::signal(InputEvent::KeyDown);
            typeEv.text = "lumen";
            app.onInput(typeEv);
            for (int i = 0; i < 20; ++i) app.tick(1.f / 60.f);

            const auto panel = app.toolbar().addressPanel();
            float topHitWhite = 0.f;
            bool sameWhite = true;
            auto hdrRuns = [&]() {
                DrawList dl;
                app.buildDrawList(dl, renderer);
                std::vector<std::string> runs;
                for (const auto& t : dl.texts) {
                    if (t.tier != 2 || !panel.contains({t.x, t.y}) || t.color.x <= 1.001f) continue;
                    if (topHitWhite == 0.f) topHitWhite = t.color.x;
                    sameWhite &= t.color.x == topHitWhite && t.color.y == topHitWhite && t.color.z == topHitWhite;
                    runs.push_back(t.text);
                }
                return runs;
            };
            const auto topHit = hdrRuns();
            if (topHitWhite <= 1.05f || std::any_of(topHit.begin(), topHit.end(), [](const auto& run) { return run.starts_with("sf:"); }))
                return (std::cerr << "Top Hit did not enable label-only HDR!\n", 1);

            auto mv = InputEvent::signal(InputEvent::MouseMove);
            mv.x = panel.center().x;
            mv.y = panel.y + 96.f;
            app.onInput(mv);
            if (hdrRuns() != std::vector<std::string>{"lumen"})
                return (std::cerr << "Hover did not isolate the search match!\n", 1);

            mv.y = panel.bottom() - 28.f;
            app.onInput(mv);
            const std::vector<std::string> bookmarkMatches{"Lumen", "lumen"};
            if (hdrRuns() != bookmarkMatches || !sameWhite)
                return (std::cerr << "Expected HDR only on the matching bookmark title and URL runs!\n", 1);
            app.onInput(InputEvent::signal(InputEvent::PointerLeave));
            if (hdrRuns() != bookmarkMatches)
                return (std::cerr << "Pointer exit removed HDR from the selected bookmark!\n", 1);
            app.setDisplayHeadroom(1.f);
            if (!hdrRuns().empty()) return (std::cerr << "Suggestion matches exceeded SDR headroom!\n", 1);
            app.setDisplayHeadroom(2.5f);
            settings.refractiveGlassToolbar = true;
            settings.disableToolbarGlassHDR = true;
            if (!hdrRuns().empty()) return (std::cerr << "Suggestion matches ignored disabled glass HDR!\n", 1);
            settings.disableToolbarGlassHDR = false;

            auto up = InputEvent::signal(InputEvent::KeyDown);
            up.keyCode = KeyCode::UpArrow;
            app.onInput(up);
            if (hdrRuns() != std::vector<std::string>{"lumen"} || !sameWhite)
                return (std::cerr << "HDR did not follow keyboard selection to the search row!\n", 1);
            app.onInput(up);
            if (hdrRuns() != topHit) return (std::cerr << "Keyboard selection did not restore Top Hit HDR!\n", 1);
            app.onInput(up);
            if (!hdrRuns().empty()) return (std::cerr << "Clearing the selection kept HDR text!\n", 1);
        }

        // 3. Popovers & Tab Overview match live toolbar theme + macOS Ctrl+<key> & Cmd+M shortcut cleanup.
        {
            SafariumApp app(false);
            app.setViewport(1200, 800);
            for (int i = 0; i < 30; ++i) app.tick(1.f / 60.f);
            app.onInput(InputEvent::signal(InputEvent::FocusGained));
            app.toolbar().newTab();
            app.selectTab(0);
            app.navigateActiveTab("https://youtube.example/");

#ifdef __APPLE__
            // Ctrl+W, Ctrl+T, Ctrl+L, Ctrl+M on macOS must NOT trigger browser shortcuts!
            for (char ch : {'w', 't', 'l', 'm', 'f'}) {
                auto ctrlKey = InputEvent::signal(InputEvent::KeyDown);
                ctrlKey.ctrl = true;
                ctrlKey.ch = ch;
                app.onInput(ctrlKey);
            }
            if (app.toolbar().tabs.size() != 2 || app.toolbar().editing() || app.isFindBarOpen() || app.isTabMuted(0))
                return (std::cerr << "Ctrl+<key> on macOS falsely triggered a Cmd browser shortcut!\n", 1);

            // Cmd+M must NOT mute the active tab!
            auto cmdM = InputEvent::signal(InputEvent::KeyDown);
            cmdM.cmd = true;
            cmdM.ch = 'm';
            app.onInput(cmdM);
            if (app.isTabMuted(0))
                return (std::cerr << "Cmd+M falsely muted the active tab!\n", 1);
#endif
        }

        // 4. Address Bar popover, Download popover, Tab 3-line Page Menu popover, and Tab Overview match live toolbar theme.
        {
            WebEngine::shared().enableMockFallback();
            SafariumApp app(false);
            app.setViewport(1200, 800);
            app.onInput(InputEvent::signal(InputEvent::FocusGained));
            app.navigateActiveTab("https://gemini.google.com/");
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            for (int i = 0; i < 30; ++i) {
                app.tick(1.f / 60.f);
                DrawList warm;
                app.buildDrawList(warm, renderer);
            }

            // Address Bar popover in Light window over Dark toolbar must use dark glass!
            app.toolbar().focusAddress();
            for (int i = 0; i < 25; ++i) app.tick(1.f / 60.f);
            {
                DrawList dl;
                app.buildDrawList(dl, renderer);
                bool foundDarkAddrPopover = false;
                for (const auto& g : dl.glassOverlay)
                    if (g.menuSurface && g.darkMode == 1u) foundDarkAddrPopover = true;
                if (!foundDarkAddrPopover)
                    return (std::cerr << "Address Bar popover did not match dark-adapted toolbar theme!\n", 1);
            }
            auto esc = InputEvent::signal(InputEvent::KeyDown);
            esc.keyCode = KeyCode::Escape;
            app.onInput(esc);

            // Download popover in Light window over Dark toolbar must use dark glass!
            app.setDownloadsPopoverOpen(true);
            for (int i = 0; i < 25; ++i) app.tick(1.f / 60.f);
            {
                DrawList dl;
                app.buildDrawList(dl, renderer);
                bool foundDarkDlPopover = false;
                for (const auto& g : dl.glassOverlay)
                    if (g.menuSurface && g.darkMode == 1u) foundDarkDlPopover = true;
                if (!foundDarkDlPopover)
                    return (std::cerr << "Download popover did not match dark-adapted toolbar theme!\n", 1);
            }
            app.setDownloadsPopoverOpen(false);
            for (int i = 0; i < 25; ++i) app.tick(1.f / 60.f);

            // Tab 3-line Page Menu popover in Light window over Dark toolbar must use dark glass!
            {
                const lg::Rect tabR = app.toolbar().tabRect(app.toolbar().selected);
                auto down = InputEvent::signal(InputEvent::MouseDown);
                down.x = tabR.right() - 23.f;
                down.y = tabR.center().y;
                app.onInput(down);
                down.type = InputEvent::MouseUp;
                app.onInput(down);
                for (int i = 0; i < 25; ++i) app.tick(1.f / 60.f);
                DrawList dl;
                app.buildDrawList(dl, renderer);
                bool foundDarkPageMenu = false;
                for (const auto& g : dl.glassOverlay)
                    if (g.menuSurface && g.darkMode == 1u) foundDarkPageMenu = true;
                if (!app.toolbar().menuOpen() || !foundDarkPageMenu)
                    return (std::cerr << "Tab 3-line Page Menu popover did not match dark-adapted toolbar theme!\n", 1);
                app.onInput(esc);
            }

            // Tab Overview in Light window over Dark toolbar must use Swift dark #1C1C1E (0.110, 0.110, 0.118) backdrop!
            app.setTabOverviewOpen(true, true);
            {
                DrawList dl;
                app.buildDrawList(dl, renderer);
                bool foundDarkOverviewBg = false;
                for (const auto& rc : dl.uiMainRects) {
                    if (rc.w >= 1100.f && rc.h >= 600.f &&
                        std::abs(rc.fillColor.x - 0.110f) < 0.02f &&
                        std::abs(rc.fillColor.z - 0.118f) < 0.02f) {
                        foundDarkOverviewBg = true;
                    }
                }
                if (!foundDarkOverviewBg)
                    return (std::cerr << "Tab Overview did not match dark-adapted toolbar theme (#1C1C1E)!\n", 1);
            }
            app.setTabOverviewOpen(false, true);
        }

        // 5. Non-abrupt Favorites drag shadow (Start Page & Address Popover) + Start Page Recently Closed Tabs section.
        {
            {
                Json favs = Json::array();
                for (const auto& [t, u] : {std::pair{"Apple", "https://apple.com/"},
                                           std::pair{"Yandex", "https://yandex.com/"},
                                           std::pair{"Google", "https://google.com/"}}) {
                    Json o = Json::object();
                    o["title"] = Json(t);
                    o["url"] = Json(u);
                    favs.push(std::move(o));
                }
                Json::saveFile((fs::path(std::getenv("SAFARIUM_PROFILE_DIR")) / "bookmarks-cpp.json").string(), favs, 0);
            }
            SafariumApp app(false);
            app.setViewport(1200, 800);
            app.onInput(InputEvent::signal(InputEvent::FocusGained));
            for (int i = 0; i < 15; ++i) app.tick(1.f / 60.f);

            auto maxOverlayFavShadowAlpha = [&](float minSize, float maxSize) {
                DrawList dl;
                app.buildDrawList(dl, renderer);
                float bestA = 0.f;
                for (const auto& rc : dl.uiOverlayRects) {
                    if (rc.w >= minSize && rc.w <= maxSize && std::abs(rc.w - rc.h) < 1.f && rc.shadowBlur > 1.f)
                        bestA = std::max(bestA, rc.shadowColor.w);
                }
                return bestA;
            };

            // (a) Start Page Favorites drag shadow: 0 at rest -> smooth mid-lift -> full -> smooth mid-settle -> 0 at rest.
            if (maxOverlayFavShadowAlpha(55.f, 70.f) > 0.001f)
                return (std::cerr << "Start Page Favorites had resting drag shadow!\n", 1);
            // First Start Page tile at 1200x800: colX = (1200 - 738)*0.5 = 231, favoritesY = 52 + 42 = 94, tile0 = {231, 144, 80, 108}.
            InputEvent down = InputEvent::signal(InputEvent::MouseDown);
            down.x = 271.f; down.y = 180.f;
            app.onInput(down);
            InputEvent drag = InputEvent::signal(InputEvent::MouseMove);
            drag.x = 340.f; drag.y = 192.f;
            app.onInput(drag);
            app.tick(0.05f);
            const float spMidLift = maxOverlayFavShadowAlpha(55.f, 70.f);
            if (!(spMidLift > 0.01f && spMidLift < 0.27f))
                return (std::cerr << "Start Page Favorites drag shadow was abrupt on lift: " << spMidLift << '\n', 1);
            for (int i = 0; i < 20; ++i) app.tick(1.f / 60.f);
            const float spFull = maxOverlayFavShadowAlpha(55.f, 70.f);
            if (spFull < 0.26f)
                return (std::cerr << "Start Page Favorites drag shadow did not reach full strength: " << spFull << '\n', 1);
            InputEvent up = InputEvent::signal(InputEvent::MouseUp);
            up.x = 340.f; up.y = 192.f;
            app.onInput(up);
            app.tick(0.05f);
            const float spMidSettle = maxOverlayFavShadowAlpha(55.f, 70.f);
            if (!(spMidSettle > 0.01f && spMidSettle < spFull))
                return (std::cerr << "Start Page Favorites drag shadow vanished abruptly on MouseUp: " << spMidSettle << '\n', 1);
            for (int i = 0; i < 25; ++i) app.tick(1.f / 60.f);
            if (maxOverlayFavShadowAlpha(55.f, 70.f) > 0.001f)
                return (std::cerr << "Start Page Favorites drag shadow did not return to 0 after settling!\n", 1);

            // (b) Open 2 web tabs and close them so Start Page Recently Closed Tabs section populates.
            app.toolbar().newTab();
            app.selectTab(1);
            app.navigateActiveTab("https://apple.com/watch");
            app.toolbar().tabs[1].title = "Apple Watch Series 12 - Apple";
            app.toolbar().newTab();
            app.selectTab(2);
            app.navigateActiveTab("https://google.com/search?q=sf+pro");
            app.toolbar().tabs[2].title = "sf pro - Google Search";
            app.closeTab(2);
            app.closeTab(1);
            app.selectTab(0);
            for (int i = 0; i < 10; ++i) app.tick(1.f / 60.f);

            auto findStartText = [&](std::string_view needle, lg::Vec2* outPos = nullptr) {
                DrawList dl;
                app.buildDrawList(dl, renderer);
                for (const auto& t : dl.texts) {
                    if (t.text == needle) {
                        if (outPos) *outPos = {t.x, t.y};
                        return true;
                    }
                }
                return false;
            };
            lg::Vec2 pill0TextPos{}, clearPos{};
            if (!findStartText("Recently Closed Tabs") ||
                !findStartText("Clear All", &clearPos) ||
                !findStartText("sf:xmark.square.fill") ||
                !findStartText("sf pro - Google Search", &pill0TextPos) ||
                !findStartText("Apple Watch Series 12 - Apple"))
                return (std::cerr << "Start Page Recently Closed Tabs section missing header, Clear All, or closed tab pills!\n", 1);

            // Verify 40pt tall r=20pt capsule pills rendered in backdropRects.
            {
                DrawList dl;
                app.buildDrawList(dl, renderer);
                int capsuleCount = 0;
                for (const auto& rc : dl.backdropRects) {
                    if (std::abs(rc.h - 40.f) < 0.5f && std::abs(rc.radius - 20.f) < 0.5f && rc.w > 300.f)
                        ++capsuleCount;
                }
                if (capsuleCount != 2)
                    return (std::cerr << "Expected 2 Recently Closed Tabs 40pt capsule pills, got " << capsuleCount << '\n', 1);
            }

            // Clicking pill 0 reopens "sf pro - Google Search", leaving 1 closed tab remaining.
            InputEvent clickPill = InputEvent::signal(InputEvent::MouseDown);
            clickPill.x = pill0TextPos.x + 20.f; clickPill.y = pill0TextPos.y;
            app.onInput(clickPill);
            clickPill.type = InputEvent::MouseUp;
            app.onInput(clickPill);
            if (app.toolbar().tabs.size() != 2 || app.toolbar().recentlyClosed.size() != 1)
                return (std::cerr << "Clicking Recently Closed Tabs pill did not reopen tab!\n", 1);

            // Address Popover Favorites drag shadow on the reopened web tab (non-abrupt lift & settle).
            app.selectTab(1);
            app.toolbar().focusAddress();
            auto clearQ = InputEvent::signal(InputEvent::KeyDown);
            clearQ.keyCode = KeyCode::Backspace;
            app.onInput(clearQ);
            for (int i = 0; i < 15; ++i) app.tick(1.f / 60.f);
            {
                DrawList dl;
                app.buildDrawList(dl, renderer);
                const lg::Rect panel = app.toolbar().addressPanel();
                const float fav0X = panel.x + 38.f + 25.f;
                const float fav0Y = panel.y + 70.f + 25.f;
                if (maxOverlayFavShadowAlpha(42.f, 65.f) > 0.001f)
                    return (std::cerr << "Address Popover Favorites had resting drag shadow!\n", 1);
                InputEvent pDown = InputEvent::signal(InputEvent::MouseDown);
                pDown.x = fav0X; pDown.y = fav0Y;
                app.onInput(pDown);
                InputEvent pDrag = InputEvent::signal(InputEvent::MouseMove);
                pDrag.x = fav0X + 64.f; pDrag.y = fav0Y + 8.f;
                app.onInput(pDrag);
                app.tick(0.05f);
                const float popMidLift = maxOverlayFavShadowAlpha(42.f, 65.f);
                if (!(popMidLift > 0.01f && popMidLift < 0.41f))
                    return (std::cerr << "Address Popover Favorites drag shadow was abrupt on lift: " << popMidLift << '\n', 1);
                for (int i = 0; i < 20; ++i) app.tick(1.f / 60.f);
                const float popFull = maxOverlayFavShadowAlpha(42.f, 65.f);
                if (popFull < 0.26f)
                    return (std::cerr << "Address Popover Favorites drag shadow did not reach full strength: " << popFull << '\n', 1);
                InputEvent pUp = InputEvent::signal(InputEvent::MouseUp);
                pUp.x = fav0X + 64.f; pUp.y = fav0Y + 8.f;
                app.onInput(pUp);
                app.tick(0.05f);
                const float popMidSettle = maxOverlayFavShadowAlpha(42.f, 65.f);
                if (!(popMidSettle > 0.01f && popMidSettle < popFull))
                    return (std::cerr << "Address Popover Favorites drag shadow vanished abruptly on MouseUp: " << popMidSettle << '\n', 1);
                for (int i = 0; i < 25; ++i) app.tick(1.f / 60.f);
                if (maxOverlayFavShadowAlpha(42.f, 65.f) > 0.001f)
                    return (std::cerr << "Address Popover Favorites drag shadow did not fade back to 0!\n", 1);
                auto esc = InputEvent::signal(InputEvent::KeyDown);
                esc.keyCode = KeyCode::Escape;
                app.onInput(esc);
            }

            // Switch back to Start Page and click "Clear All" to empty and hide Recently Closed Tabs.
            app.selectTab(0);
            for (int i = 0; i < 5; ++i) app.tick(1.f / 60.f);
            if (!findStartText("Clear All", &clearPos))
                return (std::cerr << "Clear All missing before clear click!\n", 1);
            InputEvent clickClear = InputEvent::signal(InputEvent::MouseDown);
            clickClear.x = clearPos.x - 10.f; clickClear.y = clearPos.y;
            app.onInput(clickClear);
            clickClear.type = InputEvent::MouseUp;
            app.onInput(clickClear);
            if (!app.toolbar().recentlyClosed.empty() || findStartText("Recently Closed Tabs"))
                return (std::cerr << "Clear All did not empty and hide Recently Closed Tabs section!\n", 1);

            // (c) Tab Overview toolbar & Start Page backdrop transition:
            // Sidebar + Share buttons inactive and Back/Forward hidden while Tab Overview is active,
            // and Tab Overview -> Start Page backdrop dissolves smoothly (no 1-frame 1.0 -> 0.0 snap or dark-to-light pop).
            app.selectTab(1);
            app.navigateActiveTab("https://apple.com/");
            for (int i = 0; i < 6; ++i) app.tick(1.f / 60.f);
            auto findShareBtnEnabled = [&]() -> int {
                for (const auto& btn : app.toolbar().actionGroup().buttons) {
                    if (btn.symbol == "sf:square.and.arrow.up") return btn.enabled ? 1 : 0;
                }
                return -1;
            };
            {
                DrawList beforeOv;
                app.buildDrawList(beforeOv, renderer);
                if (!app.toolbar().canGoBack || app.toolbar().navigationGroup().frame.w <= 0.f ||
                    app.toolbar().sidebarGroup().buttons.empty() || !app.toolbar().sidebarGroup().buttons[0].enabled ||
                    findShareBtnEnabled() != 1)
                    return (std::cerr << "Expected enabled Sidebar/Share and visible Back/Forward before Tab Overview!\n", 1);
            }
            app.setTabOverviewOpen(true, true);
            {
                DrawList inOv;
                app.buildDrawList(inOv, renderer);
                if (app.toolbar().sidebarGroup().buttons.empty() || app.toolbar().sidebarGroup().buttons[0].enabled)
                    return (std::cerr << "Sidebar button remained active in Tab Overview!\n", 1);
                if (findShareBtnEnabled() != 0)
                    return (std::cerr << "Share button remained active in Tab Overview!\n", 1);
                if (app.toolbar().navigationGroup().frame.w > 0.5f || !app.toolbar().navigationGroup().buttons.empty())
                    return (std::cerr << "Back/Forward remained visible in Tab Overview!\n", 1);
                app.openShareMenu();
                if (app.isShareMenuOpen())
                    return (std::cerr << "Share menu opened while Tab Overview was active!\n", 1);
                const lg::Rect sbCell = app.toolbar().sidebarGroup().cell(0);
                InputEvent sbClick = InputEvent::signal(InputEvent::MouseDown);
                sbClick.x = sbCell.center().x; sbClick.y = sbCell.center().y;
                app.onInput(sbClick);
                sbClick.type = InputEvent::MouseUp;
                app.onInput(sbClick);
                auto cmdShiftL = InputEvent::signal(InputEvent::KeyDown);
#ifdef __APPLE__
                cmdShiftL.cmd = true;
#else
                cmdShiftL.ctrl = true;
#endif
                cmdShiftL.shift = true;
                cmdShiftL.ch = 'l';
                app.onInput(cmdShiftL);
                if (app.toolbar().sidebarVisible)
                    return (std::cerr << "Inactive Sidebar button or shortcut opened Sidebar during Tab Overview!\n", 1);
            }
            app.setTabOverviewOpen(false, true);
            {
                DrawList afterOv;
                app.buildDrawList(afterOv, renderer);
                if (!app.toolbar().sidebarGroup().buttons[0].enabled || findShareBtnEnabled() != 1 ||
                    app.toolbar().navigationGroup().frame.w <= 0.f)
                    return (std::cerr << "Exiting Tab Overview did not restore Sidebar/Share enablement and Back/Forward!\n", 1);
            }

            // Verify animated Tab Overview enter/exit glides Back/Forward smoothly with its standard toolbar curve (never snapping):
            {
                app.setReducedMotion(false);
                app.toolbar().setReducedMotion(false);
                const float fullNavW = app.toolbar().navigationGroup().frame.w;
                if (fullNavW < 35.f)
                    return (std::cerr << "Expected full Back button width before animated Tab Overview enter!\n", 1);

                app.setTabOverviewOpen(true, false);
                if (app.toolbar().navigationGroup().frame.w < fullNavW - 0.5f)
                    return (std::cerr << "Entering Tab Overview snapped Back/Forward width to 0 on frame 0!\n", 1);
                float prevW = fullNavW;
                int shrinkMidFrames = 0;
                for (int frame = 0; frame < 40; ++frame) {
                    app.tick(1.f / 120.f);
                    const float w = app.toolbar().navigationGroup().frame.w;
                    if (w > prevW + 0.05f)
                        return (std::cerr << "Back/Forward width jumped backward while hiding into Tab Overview!\n", 1);
                    if (w > 1.f && w < fullNavW - 1.f) ++shrinkMidFrames;
                    prevW = w;
                }
                if (shrinkMidFrames < 8 || prevW > 0.05f) {
                    std::cerr << "Abrupt or incomplete Back/Forward hide on Tab Overview enter (midFrames="
                              << shrinkMidFrames << ", endW=" << prevW << ")\n";
                    return 1;
                }

                app.setTabOverviewOpen(false, false);
                if (app.toolbar().navigationGroup().frame.w > 0.5f)
                    return (std::cerr << "Exiting Tab Overview snapped Back/Forward to full width on frame 0!\n", 1);
                prevW = 0.f;
                int growMidFrames = 0;
                for (int frame = 0; frame < 40; ++frame) {
                    app.tick(1.f / 120.f);
                    const float w = app.toolbar().navigationGroup().frame.w;
                    if (w < prevW - 0.05f)
                        return (std::cerr << "Back/Forward width jumped backward while showing out of Tab Overview!\n", 1);
                    if (w > 1.f && w < fullNavW - 1.f) ++growMidFrames;
                    prevW = w;
                }
                if (growMidFrames < 8 || std::abs(prevW - fullNavW) > 0.1f) {
                    std::cerr << "Abrupt or incomplete Back/Forward show on Tab Overview exit (midFrames="
                              << growMidFrames << ", endW=" << prevW << ", fullW=" << fullNavW << ")\n";
                    return 1;
                }
            }

            // The native blur must stay visible behind the grid and the moving
            // Start Page. Check both passes, since an opaque fill can hide live blur.
            auto overviewTint = [&]() -> float {
                DrawList dl;
                app.buildDrawList(dl, renderer);
                if (dl.backdrop.style != uint32_t(lg::BackdropStyle::BehindWindowBlur)) return -1.f;
                for (const auto& rc : dl.backdropRects) {
                    if (rc.w >= 1199.f && rc.h >= 799.f && rc.fillColor.w >= .999f) return -1.f;
                }
                for (const auto& rc : dl.uiMainRects) {
                    if (rc.w >= 1199.f && rc.h >= 650.f) return rc.fillColor.w;
                }
                return 0.f;
            };
            for (bool testDark : {false, true}) {
                app.setDarkMode(testDark, true);
                app.selectTab(0);
                app.setTabOverviewOpen(true, false);
                float prev = 0.f;
                for (int frame = 0; frame < 32; ++frame) {
                    const float tint = overviewTint();
                    if (tint < prev - .001f || tint >= .999f || (!frame && tint > .001f))
                        return (std::cerr << "Start Page backdrop interrupted opening Tab Overview\n", 1);
                    prev = tint;
                    app.tick(1.f / 120.f);
                }
                if (prev <= .1f) return (std::cerr << "Missing Tab Overview tint\n", 1);
                app.setTabOverviewOpen(false, true);
                app.selectTab(1);
                // Web-tab Tab Overview keeps an opaque backdrop (no behind-window blur
                // whitening or window-opacity flip stall) during animated open and settled grid.
                app.setTabOverviewOpen(true, false);
                for (int frame = 0; frame < 30; ++frame) {
                    app.tick(1.f / 120.f);
                    DrawList dl;
                    app.buildDrawList(dl, renderer);
                    if (dl.backdrop.style == uint32_t(lg::BackdropStyle::BehindWindowBlur))
                        return (std::cerr << "Web-tab Tab Overview unexpectedly enabled behind-window blur\n", 1);
                    float ovAlpha = 0.f;
                    for (const auto& rc : dl.uiMainRects)
                        if (rc.w >= 1199.f && rc.h >= 650.f) ovAlpha = rc.fillColor.w;
                    if (ovAlpha < 0.995f)
                        return (std::cerr << "Web-tab Tab Overview backdrop whitened/faded during transition: "
                                          << ovAlpha << "\n", 1);
                }
                prev = 1.f;
                // Click Start Page card (slot 0 in grid):
                InputEvent cardDown = InputEvent::signal(InputEvent::MouseDown);
                cardDown.x = 260.f; cardDown.y = 180.f;
                app.onInput(cardDown);
                cardDown.type = InputEvent::MouseUp;
                app.onInput(cardDown);

                int intermediate = 0;
                for (int frame = 0; frame < 40; ++frame) {
                    app.tick(1.f / 120.f);
                    const float tint = overviewTint();
                    if (app.toolbar().navigationGroup().frame.w > 0.05f)
                        return (std::cerr << "Exiting Tab Overview into Start Page falsely popped Back/Forward buttons in!\n", 1);
                    if (tint < 0.f || tint > prev + .001f || prev - tint > .22f)
                        return (std::cerr << "Start Page backdrop interrupted closing Tab Overview: "
                                          << prev << " -> " << tint << "\n", 1);
                    if (tint > .01f && tint < prev) ++intermediate;
                    prev = tint;
                }
                if (intermediate < 8 || prev > .005f)
                    return (std::cerr << "Abrupt or incomplete Start Page backdrop transition\n", 1);
            }
            app.setDarkMode(false, true);

            // (d) Tab Overview middle-click tab close (blocked when 1 tab remains) + smooth card close & grid reflow:
            app.toolbar().newTab();
            app.selectTab(2);
            app.navigateActiveTab("https://wikipedia.org/");
            app.toolbar().tabs[2].title = "Wikipedia";
            for (int i = 0; i < 6; ++i) app.tick(1.f / 60.f);
            if (app.toolbar().tabs.size() != 3)
                return (std::cerr << "Expected 3 tabs before Tab Overview middle-click test!\n", 1);

            app.setTabOverviewOpen(true, true);
            app.tick(1.f / 120.f);

            auto findCardTitleX = [&](std::string_view needle) -> float {
                DrawList dl;
                app.buildDrawList(dl, renderer);
                for (const auto& t : dl.texts) {
                    if (t.y > 60.f && t.text.find(needle) != std::string::npos) return t.x;
                }
                return -1.0f;
            };
            const float wikiStartX = findCardTitleX("Wikipedia");
            if (wikiStartX < 0.f)
                return (std::cerr << "Could not find Wikipedia card in 3-tab Tab Overview!\n", 1);

            // Middle-press on card 1 (slot 1 in 4-item / 4-col grid @ 1200x800 -> card x ~ 330..590, y ~ 115..296)
            // and release outside: must NOT close.
            {
                InputEvent midCancel = InputEvent::signal(InputEvent::MiddleMouseDown);
                midCancel.x = 450.f; midCancel.y = 200.f;
                app.onInput(midCancel);
                midCancel.type = InputEvent::MiddleMouseUp;
                midCancel.x = 40.f; midCancel.y = 200.f;
                app.onInput(midCancel);
                if (app.toolbar().tabs.size() != 3)
                    return (std::cerr << "Middle-click released outside card should not close tab!\n", 1);
            }

            // Middle-click card 1 (active Apple tab): must close smoothly while keeping Tab Overview open (no zoom bounce),
            // fading out the closed card ghost and smoothly reflowing Wikipedia from 4-col x to 3-col x!
            {
                InputEvent midClose = InputEvent::signal(InputEvent::MiddleMouseDown);
                midClose.x = 450.f; midClose.y = 200.f;
                app.onInput(midClose);
                midClose.type = InputEvent::MiddleMouseUp;
                app.onInput(midClose);
                if (app.toolbar().tabs.size() != 2 || !app.isTabOverviewOpen())
                    return (std::cerr << "Middle-click on Tab Overview card did not close tab while keeping overview open!\n", 1);

                app.tick(0.05f); // mid-flight (~50ms into 180ms ghost fade / 240ms reflow)
                const float wikiMidX = findCardTitleX("Wikipedia");
                DrawList midDl;
                app.buildDrawList(midDl, renderer);
                bool sawFadingGhost = false;
                for (const auto& rc : midDl.uiMainRects) {
                    if (rc.y > 100.f && rc.w > 180.f && rc.w < 260.f && rc.fillColor.w > 0.05f && rc.fillColor.w < 0.95f)
                        sawFadingGhost = true;
                }
                for (int i = 0; i < 30; ++i) app.tick(1.f / 60.f);
                const float wikiEndX = findCardTitleX("Wikipedia");
                if (!sawFadingGhost || !(std::abs(wikiMidX - wikiStartX) > 4.f && std::abs(wikiEndX - wikiMidX) > 4.f)) {
                    std::cerr << "Tab close in Tab Overview was abrupt (ghost=" << sawFadingGhost
                              << ", startX=" << wikiStartX << ", midX=" << wikiMidX << ", endX=" << wikiEndX << ")!\n";
                    return 1;
                }
            }

            // Middle-click remaining web card (2 tabs -> 1 tab): closes down to 1 tab smoothly.
            {
                const float remWikiX = findCardTitleX("Wikipedia");
                InputEvent midClose2 = InputEvent::signal(InputEvent::MiddleMouseDown);
                midClose2.x = remWikiX; midClose2.y = 200.f;
                app.onInput(midClose2);
                midClose2.type = InputEvent::MiddleMouseUp;
                app.onInput(midClose2);
                if (app.toolbar().tabs.size() != 1 || !app.isTabOverviewOpen())
                    return (std::cerr << "Middle-click with 2 tabs did not close second tab!\n", 1);
                for (int i = 0; i < 25; ++i) app.tick(1.f / 60.f);
            }

            // Now only 1 tab remains: middle-clicking the last card MUST NOT close it!
            {
                DrawList singleDl;
                app.buildDrawList(singleDl, renderer);
                float lastCardX = 320.f;
                for (const auto& rc : singleDl.uiMainRects) {
                    if (rc.y > 100.f && rc.w > 250.f && rc.h > 140.f) { lastCardX = rc.x + rc.w * 0.5f; break; }
                }
                InputEvent midSingle = InputEvent::signal(InputEvent::MiddleMouseDown);
                midSingle.x = lastCardX; midSingle.y = 200.f;
                app.onInput(midSingle);
                midSingle.type = InputEvent::MiddleMouseUp;
                app.onInput(midSingle);
                if (app.toolbar().tabs.size() != 1 || !app.isTabOverviewOpen())
                    return (std::cerr << "Middle-clicking the sole remaining tab in Tab Overview closed it!\n", 1);
            }
            app.setTabOverviewOpen(false, true);
        }

        // 15. Persist & restore per-tab Back/Forward history across browser quit/reopen, menus, duplicate, and reopen closed tab.
        {
            WebEngine::shared().enableMockFallback();
            {
                auto profile1 = std::make_shared<BrowserProfile>();
                profile1->tabGroups.updateGroupTabs(0, {}, 0);
                SafariumApp s1(false, profile1);
                s1.setViewport(1200, 800);
                s1.settingsStore().data().restoreSessionOnLaunch = true;
                s1.settingsStore().save();
                s1.openInitialTabs(true);

                // Tab 0: Start Page -> apple.com -> youtube.com -> stripe.com, then step Back once to youtube.com.
                s1.navigateActiveTab("https://apple.com/");
                s1.navigateActiveTab("https://youtube.com/");
                s1.navigateActiveTab("https://stripe.com/");
                s1.toolbar().onAction(BrowserToolbar::Action::Back, -1);
                if (s1.toolbar().tabs[0].address != "https://youtube.com/" ||
                    !s1.toolbar().canGoBack || !s1.toolbar().canGoForward) {
                    std::cerr << "Pre-save Tab 0 unexpected history state (addr=" << s1.toolbar().tabs[0].address << ")!\n";
                    return 1;
                }

                // Tab 1: Start Page -> ycombinator.com -> gemini.google.com
                s1.toolbar().newTab();
                s1.selectTab(1);
                s1.navigateActiveTab("https://ycombinator.com/");
                s1.navigateActiveTab("https://gemini.google.com/");
                if (s1.toolbar().selected != 1 || !s1.toolbar().canGoBack || s1.toolbar().canGoForward)
                    return (std::cerr << "Pre-save Tab 1 unexpected history state!\n", 1);

                s1.selectTab(0);
                // Quit path: closeWebTabs(true) on primaryWindow must auto-persist session + per-tab back/forward stacks.
                s1.closeWebTabs(true);
            }

            {
                auto profile2 = std::make_shared<BrowserProfile>();
                SafariumApp s2(false, profile2);
                s2.setViewport(1200, 800);
                s2.openInitialTabs(true);

                if (s2.toolbar().tabs.size() != 2 || s2.toolbar().selected != 0)
                    return (std::cerr << "Reopen did not restore 2 tabs with selected=0!\n", 1);
                if (s2.toolbar().tabs[0].address != "https://youtube.com/" ||
                    !s2.toolbar().canGoBack || !s2.toolbar().canGoForward) {
                    std::cerr << "Reopened Tab 0 lost canGoBack/canGoForward on frame 0 (back="
                              << s2.toolbar().canGoBack << ", fwd=" << s2.toolbar().canGoForward << ")!\n";
                    return 1;
                }

                // Verify Back & Forward long-press/right-click history menus after reopen.
                std::vector<ContextMenu::Item> backItems, fwdItems;
                s2.toolbar().prepareHistoryMenu(false, true, backItems);
                s2.toolbar().prepareHistoryMenu(true, true, fwdItems);
                if (backItems.size() != 2 || backItems[0].label != "https://apple.com/" ||
                    backItems[1].label != "safarium://start" ||
                    fwdItems.size() != 1 || fwdItems[0].label != "https://stripe.com/") {
                    std::cerr << "Reopened Tab 0 history menus mismatch (back=" << backItems.size()
                              << ", fwd=" << fwdItems.size() << ")!\n";
                    return 1;
                }

                // Lazy background Tab 1: select and verify restored Back stack all the way to Start Page.
                s2.selectTab(1);
                if (s2.toolbar().tabs[1].address != "https://gemini.google.com/" ||
                    !s2.toolbar().canGoBack || s2.toolbar().canGoForward)
                    return (std::cerr << "Reopened lazy Tab 1 lost history flags!\n", 1);
                s2.toolbar().onAction(BrowserToolbar::Action::Back, -1);
                if (s2.toolbar().tabs[1].address != "https://ycombinator.com/" ||
                    !s2.toolbar().canGoBack || !s2.toolbar().canGoForward)
                    return (std::cerr << "Reopened Tab 1 first Back step failed!\n", 1);
                s2.toolbar().onAction(BrowserToolbar::Action::Back, -1);
                if (!s2.toolbar().tabs[1].address.empty() ||
                    s2.toolbar().canGoBack || !s2.toolbar().canGoForward)
                    return (std::cerr << "Reopened Tab 1 Back to Start Page failed or looped!\n", 1);
                s2.toolbar().onAction(BrowserToolbar::Action::Forward, -1);
                if (s2.toolbar().tabs[1].address != "https://ycombinator.com/" ||
                    !s2.toolbar().canGoBack || !s2.toolbar().canGoForward)
                    return (std::cerr << "Reopened Tab 1 Forward from Start Page failed!\n", 1);

                // Return to Tab 0, step Forward to stripe.com, then jump straight to Start Page via Back menu.
                s2.selectTab(0);
                s2.toolbar().onAction(BrowserToolbar::Action::Forward, -1);
                if (s2.toolbar().tabs[0].address != "https://stripe.com/" ||
                    !s2.toolbar().canGoBack || s2.toolbar().canGoForward)
                    return (std::cerr << "Reopened Tab 0 Forward to stripe.com failed!\n", 1);

                std::vector<ContextMenu::Item> jumpMenu;
                s2.toolbar().prepareHistoryMenu(false, false, jumpMenu);
                if (jumpMenu.size() != 3 || jumpMenu.back().label != "Start Page" || !jumpMenu.back().action)
                    return (std::cerr << "Expected 3 Back menu entries from stripe.com ending in Start Page!\n", 1);
                jumpMenu.back().action();
                if (!s2.toolbar().tabs[0].address.empty() || s2.toolbar().canGoBack || !s2.toolbar().canGoForward)
                    return (std::cerr << "Multi-step history menu jump to Start Page failed!\n", 1);

                // Step Forward through apple.com -> youtube.com -> stripe.com, then Back twice to apple.com.
                s2.toolbar().onAction(BrowserToolbar::Action::Forward, -1);
                if (s2.toolbar().tabs[0].address != "https://apple.com/")
                    return (std::cerr << "Forward 1 after Start Page jump mismatch: " << s2.toolbar().tabs[0].address << '\n', 1);
                s2.toolbar().onAction(BrowserToolbar::Action::Forward, -1);
                if (s2.toolbar().tabs[0].address != "https://youtube.com/")
                    return (std::cerr << "Forward 2 after Start Page jump mismatch!\n", 1);
                s2.toolbar().onAction(BrowserToolbar::Action::Forward, -1);
                if (s2.toolbar().tabs[0].address != "https://stripe.com/" || s2.toolbar().canGoForward)
                    return (std::cerr << "Forward 3 after Start Page jump mismatch!\n", 1);

                s2.toolbar().onAction(BrowserToolbar::Action::Back, -1);
                s2.toolbar().onAction(BrowserToolbar::Action::Back, -1);
                if (s2.toolbar().tabs[0].address != "https://apple.com/" || !s2.toolbar().canGoForward)
                    return (std::cerr << "Stepping back to apple.com failed!\n", 1);

                // New navigation from apple.com must clear restored forward history while keeping Back history.
                s2.navigateActiveTab("https://docs.example.com/");
                if (s2.toolbar().tabs[0].address != "https://docs.example.com/" ||
                    !s2.toolbar().canGoBack || s2.toolbar().canGoForward)
                    return (std::cerr << "New forward navigation did not clear restored forward stack!\n", 1);

                // Duplicate tab & close/reopen closed tab must both preserve Back/Forward history.
                const int dupIdx = s2.duplicateTab(0);
                if (dupIdx < 0 || s2.toolbar().selected != dupIdx || !s2.toolbar().canGoBack || s2.toolbar().canGoForward)
                    return (std::cerr << "Duplicated tab did not inherit Back/Forward history!\n", 1);
                s2.toolbar().onAction(BrowserToolbar::Action::Back, -1);
                if (s2.toolbar().tabs[dupIdx].address != "https://apple.com/" ||
                    !s2.toolbar().canGoBack || !s2.toolbar().canGoForward)
                    return (std::cerr << "Duplicated tab Back step failed!\n", 1);

                s2.closeTab(dupIdx);
                if (!s2.reopenLastClosedTab())
                    return (std::cerr << "reopenLastClosedTab failed!\n", 1);
                const int reopenedIdx = s2.toolbar().selected;
                if (s2.toolbar().tabs[reopenedIdx].address != "https://apple.com/" ||
                    !s2.toolbar().canGoBack || !s2.toolbar().canGoForward)
                    return (std::cerr << "Reopened closed tab lost Back/Forward history!\n", 1);

                s2.closeWebTabs(false);
            }
        }
        return 0;
    };
    return runChecks() == 0;
}


#ifdef __APPLE__
extern "C" bool safariumVerifyExtensionPullToRefreshGuardForTesting();
#endif

static bool exerciseFollowupVerification(const fs::path& shotDir, int argc, char** argv) {
    fs::create_directories(shotDir);
    auto makeProtoUrl = [](const std::string& host, const std::string& path) {
        return std::string("ht") + "tps://" + host + path;
    };

    // Seed bookmarks (Favorites including Yandex with reference orange #FF8666 + Reading List) and history (fast.com + recents)
    {
        Json favs = Json::array();
        auto addFav = [&](const char* title, const std::string& u) {
            Json o = Json::object();
            o["title"] = Json(title);
            o["url"] = Json(u);
            favs.push(std::move(o));
        };
        addFav("Yandex", makeProtoUrl("yandex.com", "/"));
        addFav("Apple", makeProtoUrl("www.apple.com", "/"));
        addFav("GitHub", makeProtoUrl("github.com", "/"));
        addFav("YouTube", makeProtoUrl("www.youtube.com", "/"));
        addFav("Reddit", makeProtoUrl("www.reddit.com", "/"));
        addFav("Wikipedia", makeProtoUrl("www.wikipedia.org", "/"));
        if (!Json::saveFile((fs::path(std::getenv("SAFARIUM_PROFILE_DIR")) / "bookmarks-cpp.json").string(), favs, 0))
            return false;
        BookmarksStore bs;
        bs.addBookmark("MacBook Pro - Apple", makeProtoUrl("www.apple.com", "/macbook-pro/"), "Reading List");
        bs.addBookmark("WebKit Engine", makeProtoUrl("webkit.org", "/"), "Reading List");
        bs.save();
        HistoryStore hs;
        hs.recordVisit(makeProtoUrl("fast.com", "/"), "Internet Speed Test | Fast.com");
        hs.recordVisit(makeProtoUrl("news.ycombinator.com", "/"), "Hacker News");
        hs.save();
    }

    SafariumApp app;
    auto& engine = WebEngine::shared();
    if (!engine.initialize(argc, argv, nullptr, &app.privacyEngine(), app.settingsStore().data().downloadsLocation))
        return (std::cerr << "WebEngine init failed\n", false);

    int rc = runHeadlessSession(app, 2, [&](Renderer& renderer) -> int {
        app.setReducedMotion(false);
        app.setViewport(1200, 820);
        app.onInput(InputEvent::signal(InputEvent::FocusGained));
        for (int i = 0; i < 30; ++i) app.tick(1.f / 60.f);

        auto renderShot = [&](const std::string& name, DrawList& dlOut) -> bool {
            dlOut.clear();
            app.buildDrawList(dlOut, renderer);
            dlOut.backdrop.viewportW = 1200.f;
            dlOut.backdrop.viewportH = 820.f;
            if (!renderer.renderImmediate(dlOut, true)) return false;
            const auto path = (shotDir / name).string();
            if (!renderer.captureNextFrameToPNG(path) || !renderer.renderImmediate(dlOut, true)) return false;
            return fs::exists(path);
        };

        // (A) Windows 11 Snap Layouts / Maximize button hit-testing contract on SafariumApp
        {
            auto savedLights = app.toolbar().lights;
            app.toolbar().lights.visible = true;
            app.toolbar().lights.showZoom = true;
            const auto& lc = app.toolbar().lights;
            const float step = lc.spacing > 0.f ? lc.spacing : 23.f;
            const float d = lc.diameter > 0.f ? lc.diameter : 14.f;
            const float closeX = lc.offsetX + d * 0.5f;
            const float minX   = lc.offsetX + step + d * 0.5f;
            const float zoomX  = lc.offsetX + 2.f * step + d * 0.5f;
            const float btnY   = lc.offsetY + d * 0.5f;
            const bool hitZoom = app.isMaximizeButton(zoomX, btnY);
            const bool hitOther = app.isMaximizeButton(closeX, btnY) || app.isMaximizeButton(minX, btnY) || app.isMaximizeButton(600.f, btnY);
            app.setDownloadsPopoverOpen(true);
            const bool hitWhileModal = app.isMaximizeButton(zoomX, btnY);
            app.setDownloadsPopoverOpen(false);
            app.toolbar().lights = savedLights;
            if (!hitZoom || hitOther || hitWhileModal)
                return (std::cerr << "isMaximizeButton failed: hitZoom=" << hitZoom << " hitOther=" << hitOther << " modal=" << hitWhileModal << "\n", 1);
        }

        // (B) Addressbar Popover: Favorites 0.33f squircle radius, 11.8pt Regular #484848 font, & 22pt/19pt popover boxes
        {
            app.bookmarksStore().addBookmark("Yandex", makeProtoUrl("yandex.com", "/"), "Favorites");
            app.historyStore().recordVisit(makeProtoUrl("fast.com", "/"), "Internet Speed Test | Fast.com");
            app.historyStore().recordVisit(makeProtoUrl("news.ycombinator.com", "/"), "Hacker News");
            app.bookmarksStore().addBookmark("MacBook Pro - Apple", makeProtoUrl("www.apple.com", "/macbook-pro/"), "Reading List");
            app.bookmarksStore().addBookmark("WebKit Engine", makeProtoUrl("webkit.org", "/"), "Reading List");
            app.navigateActiveTab(makeProtoUrl("www.reddit.com", "/"));
            auto cmdL = InputEvent::signal(InputEvent::KeyDown);
#ifdef __APPLE__
            cmdL.cmd = true;
#else
            cmdL.ctrl = true;
#endif
            cmdL.ch = 'l';
            app.onInput(cmdL);
            for (int i = 0; i < 30; ++i) app.tick(1.f / 60.f);

            DrawList dl;
            if (!renderShot("verify_01_address_popover.png", dl))
                return (std::cerr << "Failed capturing verify_01_address_popover.png\n", 1);

            const lg::Rect panel = app.toolbar().addressPanel();
            bool sawFavSquircle = false, sawYandexFont = false, sawRecent22 = false, sawReading19 = false;
            for (const auto& r : dl.uiOverlayRects) {
                if (r.w >= 48.f && r.w <= 67.f && std::abs(r.w - r.h) < 0.2f && std::abs(r.radius - r.w * 0.33f) < 0.25f)
                    sawFavSquircle = true;
                if (r.w > 150.f && std::abs(r.h - 156.f) < 1.f && std::abs(r.radius - 22.f) < 0.25f)
                    sawRecent22 = true;
                if (r.w > 300.f && std::abs(r.h - 58.f) < 1.f && std::abs(r.radius - 19.f) < 0.25f)
                    sawReading19 = true;
            }
            for (const auto& img : dl.images) {
                if (img.frame.w >= 48.f && img.frame.w <= 67.f && std::abs(img.frame.w - img.frame.h) < 0.2f &&
                    std::abs(img.style.radius - img.frame.w * 0.33f) < 0.25f)
                    sawFavSquircle = true;
            }
            for (const auto& t : dl.texts) {
                if (t.text == "Yandex" && panel.contains({t.x, t.y})) {
                    if (std::abs(t.sizePt - 11.8f) < 0.05f && t.weight == FontWeight::Regular &&
                        std::abs(t.color.x - float(0x48) / 255.f) < 0.02f)
                        sawYandexFont = true;
                }
            }
            if (!sawFavSquircle || !sawYandexFont || !sawRecent22 || !sawReading19) {
                std::cerr << "Popover check failed: fav=" << sawFavSquircle << " font=" << sawYandexFont
                          << " recent22=" << sawRecent22 << " reading19=" << sawReading19 << "\n";
                return 1;
            }

            // (C) Up/Down arrow auto-fill in address bar matching reference video
            auto typeF = InputEvent::signal(InputEvent::KeyDown);
            typeF.text = "f";
            app.onInput(typeF);
            for (int i = 0; i < 10; ++i) app.tick(1.f / 60.f);

            DrawList dlTopHit;
            if (!renderShot("verify_02_autofill_tophit.png", dlTopHit))
                return (std::cerr << "Failed capturing verify_02_autofill_tophit.png\n", 1);
            if (app.toolbar().addressEditorText() != "fast.com" ||
                app.toolbar().addressSelectionStart() != 1 ||
                app.toolbar().addressSelectionEnd() != 8 ||
                !app.toolbar().addressCompletion.suffixSelected ||
                app.toolbar().addressCompletion.suffix.find(" — Internet Speed Test") != 0) {
                std::cerr << "TopHit auto-fill mismatch: text=" << app.toolbar().addressEditorText()
                          << " sfx=" << app.toolbar().addressCompletion.suffix << "\n";
                return 1;
            }

            // DownArrow to Search Suggestion row
            auto down = InputEvent::signal(InputEvent::KeyDown);
            down.keyCode = KeyCode::DownArrow;
            for (int step = 0; step < 6; ++step) {
                app.onInput(down);
                if (app.toolbar().addressCompletion.symbolOverride == "sf:magnifyingglass" &&
                    app.toolbar().addressCompletion.suffix.find(" — Search ") == 0)
                    break;
            }
            DrawList dlSearch;
            if (!renderShot("verify_03_autofill_search.png", dlSearch))
                return (std::cerr << "Failed capturing verify_03_autofill_search.png\n", 1);
            if (app.toolbar().addressCompletion.symbolOverride != "sf:magnifyingglass" ||
                app.toolbar().addressCompletion.suffix.find(" — Search ") != 0 ||
                !app.toolbar().addressCompletion.suffixSelected) {
                std::cerr << "Search suggestion auto-fill mismatch!\n";
                return 1;
            }

            // UpArrow all the way past Row 0 to -1 restores typed "f" unselected
            auto up = InputEvent::signal(InputEvent::KeyDown);
            up.keyCode = KeyCode::UpArrow;
            for (int step = 0; step < 8; ++step) {
                app.onInput(up);
                if (!app.toolbar().addressHasSelection()) break;
            }
            if (app.toolbar().addressEditorText() != "f" || app.toolbar().addressHasSelection() ||
                app.toolbar().addressCompletion.suffixSelected) {
                std::cerr << "UpArrow to -1 did not restore typed 'f' unselected!\n";
                return 1;
            }

            auto esc = InputEvent::signal(InputEvent::KeyDown);
            esc.keyCode = KeyCode::Escape;
            app.onInput(esc);
            app.onInput(esc);
            for (int i = 0; i < 15; ++i) app.tick(1.f / 60.f);
        }

        // (D) Start Page Favorites (0.33f squircle + 11.8pt Regular #484848 / dark rgba(1,1,1,0.88)) & Start Page Boxes (22pt cards, 16pt stat tiles)
        {
            app.toolbar().newTab(); // Opens clean Start Page tab as selected
            for (int i = 0; i < 25; ++i) app.tick(1.f / 60.f);
            DrawList dlStartLight;
            if (!renderShot("verify_04a_startpage_light.png", dlStartLight))
                return (std::cerr << "Failed capturing verify_04a_startpage_light.png\n", 1);

            bool sawStartFavSquircle = false, sawStartYandexFont = false, sawStartRecent22 = false, sawStartPrivacy22 = false, sawStartStat16 = false;
            for (const auto& r : dlStartLight.uiMainRects) {
                if (std::abs(r.w - 72.f) < 0.5f && std::abs(r.h - 72.f) < 0.5f && std::abs(r.radius - 72.f * 0.33f) < 0.25f)
                    sawStartFavSquircle = true;
                if (r.w > 180.f && std::abs(r.h - 156.f) < 1.f && std::abs(r.radius - 22.f) < 0.25f)
                    sawStartRecent22 = true;
                if (r.w > 400.f && std::abs(r.h - safarium::Metrics::kPrivacyCardH) < 1.f && std::abs(r.radius - 22.f) < 0.25f)
                    sawStartPrivacy22 = true;
                if (r.w > 100.f && std::abs(r.h - safarium::Metrics::kPrivacyStatH) < 1.f && std::abs(r.radius - 16.f) < 0.25f)
                    sawStartStat16 = true;
            }
            for (const auto& img : dlStartLight.images) {
                if (std::abs(img.frame.w - 72.f) < 0.5f && std::abs(img.frame.h - 72.f) < 0.5f &&
                    std::abs(img.style.radius - 72.f * 0.33f) < 0.25f)
                    sawStartFavSquircle = true;
            }
            for (const auto& t : dlStartLight.texts) {
                if (t.text == "Yandex" && t.y > 90.f) {
                    if (std::abs(t.sizePt - 11.8f) < 0.05f && t.weight == FontWeight::Regular &&
                        std::abs(t.color.x - float(0x48) / 255.f) < 0.02f)
                        sawStartYandexFont = true;
                }
            }
            if (!sawStartFavSquircle || !sawStartYandexFont || !sawStartRecent22 || !sawStartPrivacy22 || !sawStartStat16) {
                std::cerr << "Start Page check failed: fav=" << sawStartFavSquircle << " font=" << sawStartYandexFont
                          << " recent22=" << sawStartRecent22 << " priv22=" << sawStartPrivacy22 << " stat16=" << sawStartStat16 << "\n";
                return 1;
            }
            app.closeTab(app.toolbar().selected);
            for (int i = 0; i < 15; ++i) app.tick(1.f / 60.f);
        }

        // (E) Background Tab Drag Switch-First-Then-Drag (Compact, Separate, Vertical) + Translucent Lifted Tab
        {
            app.toolbar().newTab();
            app.toolbar().newTab();
            app.selectTab(0);
            for (int i = 0; i < 20; ++i) app.tick(1.f / 60.f);
            // Drag background Tab 2 while Tab 0 is active!
            const lg::Rect bgTab2 = app.toolbar().tabRect(2);
            auto md = InputEvent::signal(InputEvent::MouseDown);
            md.x = bgTab2.center().x; md.y = bgTab2.center().y;
            app.onInput(md);
            auto mv = InputEvent::signal(InputEvent::MouseMove);
            mv.x = bgTab2.center().x - 85.f; mv.y = bgTab2.center().y;
            app.onInput(mv);
            if (app.toolbar().selected < 1 || !app.toolbar().dragging()) {
                std::cerr << "Dragging background tab in SafariumApp did not switch active tab first! selected="
                          << app.toolbar().selected << " dragging=" << app.toolbar().dragging() << "\n";
                return 1;
            }
            DrawList dlDrag;
            if (!renderShot("verify_04b_bg_tab_switch_and_drag.png", dlDrag))
                return (std::cerr << "Failed capturing verify_04b_bg_tab_switch_and_drag.png\n", 1);
            auto mu = InputEvent::signal(InputEvent::MouseUp);
            mu.x = mv.x; mu.y = mv.y;
            app.onInput(mu);
            while (app.toolbar().tabs.size() > 1) app.closeTab(int(app.toolbar().tabs.size()) - 1);
            for (int i = 0; i < 15; ++i) app.tick(1.f / 60.f);
        }

        // (F) Vibrant Glassy & Transparent Context Menu + Popovers (Downloads, 3-line Page Menu, Privacy, Dark Mode)
        //     vs Unchanged Addressbar & Suggestions Popover + Reverted Toolbar Overshoot + Extension Pull-to-Refresh Guard
        {
            auto htmlPath = shotDir / "vibrant_glass_fixture.html";
            std::ofstream(htmlPath) << R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><style>
html, body { margin: 0; padding: 0; background: #ffffff; font-family: system-ui, sans-serif; height: 2200px; }
.blue-hero { height: 48px; background: #3157bb; display: none; }
.hero-grid {
  display: grid;
  grid-template-columns: 1fr 1fr 1fr;
  height: 540px;
}
.col-orange {
  background: linear-gradient(155deg, #ff5e00 0%, #ff9900 52%, #e63900 100%);
  padding: 28px; color: #fff; font-weight: 800; font-size: 32px;
}
.col-magenta {
  background: linear-gradient(155deg, #6200ea 0%, #d500f9 55%, #ff1744 100%);
  padding: 28px; color: #fff; font-weight: 800; font-size: 32px;
}
.col-vivid-right {
  background: linear-gradient(160deg, #d500f9 0%, #7c4dff 48%, #0c0e14 100%);
  padding: 28px; color: #fff; font-weight: 800; font-size: 32px;
}
</style></head><body>
<div class="blue-hero" id="blueHero"></div>
<div class="hero-grid">
  <div class="col-orange">FAST FOOD<br>CHALLENGE<br><a href="https://example.com" style="color:#fff">Menu Link</a></div>
  <div class="col-magenta">SCRUBS<br>REACTIONS<br>3x8</div>
  <div class="col-vivid-right">DOWNLOADS<br>BACKDROP<br>TEST</div>
</div>
</body></html>)HTML";

            app.navigateActiveTab("file://" + htmlPath.string());
            auto pumpCef = [&](int frames) {
                for (int i = 0; i < frames; ++i) {
                    engine.pumpMessageLoop();
                    app.tick(1.f / 60.f);
                    DrawList tmp;
                    app.buildDrawList(tmp, renderer);
                    std::this_thread::sleep_for(std::chrono::milliseconds(12));
                }
            };
            pumpCef(45);

            // 1. Open real CEF Web Context Menu over vivid orange column link (x=100, y=190)
            {
                auto cmEv = InputEvent::signal(InputEvent::ContextMenu);
                cmEv.x = 100.f; cmEv.y = 190.f;
                app.onInput(cmEv);
                for (int w = 0; w < 45 && !app.isWebContextMenuOpen(); ++w) pumpCef(1);
                if (!app.isWebContextMenuOpen())
                    return (std::cerr << "Web context menu did not open over vivid orange link\n", 1);
                DrawList dlMenu;
                if (!renderShot("verify_05a_context_menu_glass.png", dlMenu))
                    return (std::cerr << "Failed capturing verify_05a_context_menu_glass.png\n", 1);
                auto esc = InputEvent::signal(InputEvent::KeyDown);
                esc.keyCode = KeyCode::Escape;
                app.onInput(esc);
                for (int i = 0; i < 8; ++i) app.tick(1.f / 60.f);
            }

            // 2. Open Downloads Popover over vivid purple/magenta right column
            {
                app.setDownloadsPopoverOpen(true);
                for (int i = 0; i < 24; ++i) app.tick(1.f / 60.f);
                DrawList dlDownloads;
                if (!renderShot("verify_05b_downloads_popover_glass.png", dlDownloads))
                    return (std::cerr << "Failed capturing verify_05b_downloads_popover_glass.png\n", 1);
                app.setDownloadsPopoverOpen(false);
                for (int i = 0; i < 12; ++i) app.tick(1.f / 60.f);
            }

            // 3. Open 3-line Page Menu Popover over vivid orange + magenta center boundary
            {
                const lg::Rect tab0 = app.toolbar().tabRect(0);
                auto md = InputEvent::signal(InputEvent::MouseDown);
                md.x = tab0.right() - 23.f; md.y = tab0.center().y;
                app.onInput(md);
                auto mu = InputEvent::signal(InputEvent::MouseUp);
                mu.x = md.x; mu.y = md.y;
                app.onInput(mu);
                for (int i = 0; i < 24; ++i) app.tick(1.f / 60.f);
                DrawList dlPageMenu;
                if (!renderShot("verify_05c_page_menu_popover_glass.png", dlPageMenu))
                    return (std::cerr << "Failed capturing verify_05c_page_menu_popover_glass.png\n", 1);
                // Dismiss page menu
                auto esc = InputEvent::signal(InputEvent::KeyDown);
                esc.keyCode = KeyCode::Escape;
                app.onInput(esc);
                for (int i = 0; i < 12; ++i) app.tick(1.f / 60.f);
            }

            // 4. Verify Dark Mode Context Menu & Downloads Popover glass over vivid backdrop
            {
                app.setDarkMode(true, true);
                for (int i = 0; i < 10; ++i) app.tick(1.f / 60.f);
                auto cmEv = InputEvent::signal(InputEvent::ContextMenu);
                cmEv.x = 100.f; cmEv.y = 190.f;
                app.onInput(cmEv);
                for (int w = 0; w < 45 && !app.isWebContextMenuOpen(); ++w) pumpCef(1);
                DrawList dlDarkMenu;
                if (!renderShot("verify_05d_dark_context_menu_glass.png", dlDarkMenu))
                    return (std::cerr << "Failed capturing verify_05d_dark_context_menu_glass.png\n", 1);
                auto esc = InputEvent::signal(InputEvent::KeyDown);
                esc.keyCode = KeyCode::Escape;
                app.onInput(esc);
                app.setDownloadsPopoverOpen(true);
                for (int i = 0; i < 24; ++i) app.tick(1.f / 60.f);
                DrawList dlDarkDownloads;
                if (!renderShot("verify_05e_dark_downloads_popover_glass.png", dlDarkDownloads))
                    return (std::cerr << "Failed capturing verify_05e_dark_downloads_popover_glass.png\n", 1);
                app.setDownloadsPopoverOpen(false);
                app.setDarkMode(false, true);
                for (int i = 0; i < 10; ++i) app.tick(1.f / 60.f);
            }

            // 5. Verify Reverted Toolbar Overshoot: enabling #3157bb top bar and pulling down transitions toolbar toward white page canvas
            {
                app.executeActiveTabJs("document.getElementById('blueHero').style.display='block'; window.scrollTo(0, 0);");
                pumpCef(30);
                auto sampleToolbarTopBackdrop = [&](const DrawList& d) -> Vec4 {
                    Vec4 c{};
                    for (const auto& r : d.backdropRects) {
                        if (r.x == 0.f && r.y == 0.f && r.w >= 1100.f && r.h >= 40.f && r.h < 400.f)
                            c = r.fillColor;
                    }
                    return c;
                };
                DrawList dlBlueRest;
                app.buildDrawList(dlBlueRest, renderer);
                const Vec4 restBlue = sampleToolbarTopBackdrop(dlBlueRest);
                auto sendScroll = [&](ScrollPhase phase, float dy) {
                    InputEvent ev = InputEvent::signal(InputEvent::Scroll);
                    ev.x = 600.f; ev.y = 360.f; ev.dy = dy; ev.precise = true; ev.phase = phase;
                    app.onInput(ev);
                };
                sendScroll(ScrollPhase::MayBegin, 0.f);
                sendScroll(ScrollPhase::Began, 24.f);
                sendScroll(ScrollPhase::Changed, 48.f);
                DrawList dlOvershoot;
                app.buildDrawList(dlOvershoot, renderer);
                const Vec4 overshootCol = sampleToolbarTopBackdrop(dlOvershoot);
                const float delta = std::abs(overshootCol.x - restBlue.x) + std::abs(overshootCol.y - restBlue.y) + std::abs(overshootCol.z - restBlue.z);
                if (delta < 0.15f) {
                    std::cerr << "Toolbar color preservation was NOT reverted during overshoot! delta=" << delta << "\n";
                    return 1;
                }
                sendScroll(ScrollPhase::Ended, 0.f);
                pumpCef(20);
            }

            // 6. Verify Extension Spinner Suppression: both PullRefreshController reloadable=false gate AND Objective-C SXCEFPullToRefreshOverlay swizzle!
            {
                PullRefreshController pr;
                auto sEv = InputEvent::signal(InputEvent::Scroll);
                sEv.precise = true; sEv.phase = ScrollPhase::Began; sEv.dy = 44.f;
                pr.input(sEv, PullRefreshMetrics{.atTop = true, .scrollY = 0.f, .reloadable = false}, 0.0);
                sEv.phase = ScrollPhase::Changed; sEv.dy = 64.f;
                pr.input(sEv, PullRefreshMetrics{.atTop = true, .scrollY = 0.f, .reloadable = false}, 0.016);
                if (pr.isActive()) {
                    std::cerr << "PullRefreshController activated when reloadable==false on extension URL!\n";
                    return 1;
                }
#ifdef __APPLE__
                if (!safariumVerifyExtensionPullToRefreshGuardForTesting()) {
                    std::cerr << "CEF attached a duplicate spinner to a page or extension popup\n";
                    return 1;
                }
#endif
            }
        }

        std::cout << "ALL FOLLOWUP VERIFICATION CHECKS AND RETINA METAL CAPTURES PASSED!\n";
        return 0;
    });
    app.closeWebTabs();
    engine.shutdown();
    return rc == 0;
}

static int exerciseDraggedTabGlass(SafariumApp& app, Renderer& renderer, const fs::path& outDir) {
    fs::create_directories(outDir);
    auto captureScene = [&](bool dark, const char* name) {
        DrawList dl;
        ElementContext ctx{};
        ctx.vpW = 1200.f;
        ctx.vpH = 800.f;
        ctx.darkMode = dark;
        ctx.windowActive = true;
        ctx.displayHeadroom = 1.f;
        // Toolbar background + Safari compact tab track
        const Vec4 bg = dark ? Vec4::hex(0x0f0f0f, 1.f) : Vec4::hex(0xffffff, 1.f);
        dl.backdropRects.push_back(makeRectCmd(ctx, {0, 0, 1200, 800}, 0, bg));
        // Blue navbar strip below toolbar (y=52..108) matching ipsw.me
        dl.backdropRects.push_back(makeRectCmd(ctx, {0, 52, 1200, 56}, 0, Vec4::hex(0x0077f0, 1.f)));
        const lg::Rect track{220, 8, 560, 36};
        const Vec4 trackBg = dark ? Vec4::hex(0x28282a, 1.f) : Vec4::hex(0xe8e8e8, 1.f);
        dl.uiMainRects.push_back(makeRectCmd(ctx, track, 18.f, trackBg));
        // Neighbor tab (YouTube Music) with bright red circle icon + white play dot + title
        const float cy = track.center().y;
        dl.uiMainRects.push_back(makeRectCmd(ctx, {555, cy - 8.f, 16, 16}, 8.f, Vec4::hex(0xff0033, 1.f)));
        dl.uiMainRects.push_back(makeRectCmd(ctx, {560.5f, cy - 3.f, 6, 6}, 3.f, Vec4::hex(0xffffff, 1.f)));
        putTextCmd(ctx, dl, "YouTube Music", 577, cy - 0.5f, 13.f, FontWeight::Regular,
                   dark ? Vec4::hex(0xffffff, .92f) : Vec4::hex(0x1d1d1f, .92f), 0, 1);
        // Dragged ipsw.me tab card overlapping the YouTube Music icon and "You"
        const lg::Rect card{330, 10.5f, 260, 31.f};
        safarium::drawReorderingTabGlass(ctx, dl, card, 1.f,
                                         dark ? Vec4::hex(0x2c2c2e, 1.f) : Vec4::hex(0xffffff, 1.f));
        // Sharp lifted tab contents (blue icon + "ipsw.me" + reload icon) in overlay tier
        dl.uiOverlayRects.push_back(makeRectCmd(ctx, {428, cy - 6.f, 10, 12}, 2.f, Vec4::hex(0x007aff, 1.f)));
        putTextCmd(ctx, dl, "ipsw.me", 445, cy - 0.5f, 13.f, FontWeight::Regular,
                   dark ? Vec4::hex(0xffffff, .96f) : Vec4::hex(0x1d1d1f, .96f), 0, 2);
        const auto p = outDir / name;
        return renderer.captureNextFrameToPNG(p.string()) && renderer.renderImmediate(dl, true);
    };
    if (!captureScene(false, "drag_light.png") || !captureScene(true, "drag_dark.png")) return 1;
    return 0;
}

static int exerciseGlassReflection(SafariumApp& app, const fs::path& page, Renderer& renderer, const fs::path& shotDir) {
    fs::create_directories(shotDir);
    auto fail = [](const char* msg) { std::cerr << "[GlassReflTest] FAIL: " << msg << '\n'; return 1; };

    std::ofstream(page) << R"HTML(
        <!doctype html>
        <html><head><meta charset="utf-8"><title>GlassReflFixture</title>
        <style>
            * { box-sizing: border-box; margin: 0; padding: 0; font-family: -apple-system, BlinkMacSystemFont, sans-serif; }
            body { background: #ffffff; color: #1f2328; height: 4200px; }
            .gh-top { background: #f6f8fa; border-bottom: 1px solid #d0d7de; padding: 14px 20px; display: flex; align-items: center; gap: 16px; height: 64px; }
            .octo { width: 44px; height: 44px; border-radius: 50%; background: #1f2328; position: relative; margin-left: 36px; flex-shrink: 0; }
            .octo::after { content: ''; position: absolute; left: 10px; top: 10px; width: 24px; height: 22px; border-radius: 50% 50% 42% 42%; background: #ffffff; }
            .repo-title { font-size: 20px; font-weight: 700; color: #1f2328; letter-spacing: -0.2px; }
            .nav-tabs { background: #f6f8fa; border-bottom: 1px solid #d0d7de; padding: 10px 24px; display: flex; gap: 28px; font-size: 14px; font-weight: 600; color: #1f2328; }
            .hero-row { padding: 18px 32px; display: flex; align-items: center; justify-content: space-between; background: linear-gradient(90deg, #fff 0%, #fff 45%, #eaf5ee 100%); }
            .code-btn { background: #1f883d; color: #ffffff; font-size: 16px; font-weight: 700; padding: 10px 28px; border-radius: 8px; margin-right: 180px; }
            .pinch-band { margin-top: 12px; height: 220px; display: flex; align-items: center; justify-content: space-around; background: linear-gradient(90deg, #f05138 0%, #fbbc05 25%, #34a853 50%, #4285f4 75%, #6866fb 100%); color: #fff; font-size: 38px; font-weight: 800; letter-spacing: 1px; }
            .google-row { padding: 26px 40px; display: flex; align-items: center; justify-content: space-between; }
            .g-logo { font-size: 46px; font-weight: 700; letter-spacing: -1px; margin-left: 360px; }
            .g-b { color: #4285f4; } .g-r { color: #ea4335; } .g-y { color: #fbbc05; } .g-g { color: #34a853; }
            .lang-box { margin: 20px 32px 20px auto; width: 320px; }
            .lang-title { font-size: 18px; font-weight: 700; margin-bottom: 12px; }
            .lang-bar { height: 10px; border-radius: 5px; overflow: hidden; display: flex; margin-bottom: 14px; }
            .lb-swift { width: 72%; background: #f05138; }
            .lb-objcpp { width: 22%; background: #6866fb; }
            .lb-py { width: 6%; background: #3572a5; }
            .lang-row { font-size: 14px; font-weight: 600; display: flex; gap: 14px; align-items: center; margin-bottom: 8px; }
            .dot { width: 10px; height: 10px; border-radius: 50%; display: inline-block; margin-right: 4px; }
            .dark-band { margin-top: 80px; background: #0d1117; color: #f0f6fc; padding: 48px 32px; height: 900px; }
            .dark-card { display: flex; gap: 24px; align-items: center; margin-top: 24px; }
            .neon-pill { padding: 12px 28px; border-radius: 10px; font-weight: 700; font-size: 18px; }
        </style></head>
        <body>
            <div class="gh-top">
                <div class="octo"></div>
                <div class="repo-title">ElfariaKensington / Safarium</div>
            </div>
            <div class="nav-tabs"><span>&lt;&gt; Code</span><span>Issues</span><span>Pull requests</span><span>Actions</span><span>Projects</span></div>
            <div class="hero-row">
                <div style="font-size:26px;font-weight:700;">Safarium</div>
                <div class="code-btn">&lt;&gt; Code &#9662;</div>
            </div>
            <div class="google-row">
                <div class="g-logo"><span class="g-b">G</span><span class="g-r">o</span><span class="g-y">o</span><span class="g-b">g</span><span class="g-g">l</span><span class="g-r">e</span></div>
                <div class="lang-box">
                    <div class="lang-title">Languages</div>
                    <div class="lang-bar"><div class="lb-swift"></div><div class="lb-objcpp"></div><div class="lb-py"></div></div>
                    <div class="lang-row"><span><i class="dot" style="background:#f05138"></i>Swift 72.2%</span><span><i class="dot" style="background:#6866fb"></i>Objective-C++ 21.7%</span></div>
                    <div class="lang-row"><span><i class="dot" style="background:#3572a5"></i>Python 1.5%</span><span><i class="dot" style="background:#f1e05a"></i>JavaScript 1.4%</span></div>
                </div>
            </div>
            <div class="pinch-band"><span>PINCH</span><span>GLASS</span><span>OPTICS</span><span>TEST</span></div>
            <div class="dark-band">
                <div style="font-size:28px;font-weight:700;">Dark Mode Refraction Check</div>
                <div class="dark-card">
                    <div class="neon-pill" style="background:#238636;color:#fff;">Green Action</div>
                    <div class="neon-pill" style="background:#f05138;color:#fff;">Swift Orange</div>
                    <div class="neon-pill" style="background:#58a6ff;color:#0d1117;">Cyan Accent</div>
                    <div class="neon-pill" style="background:#d2a8ff;color:#0d1117;">Violet Accent</div>
                </div>
            </div>
        </body></html>
    )HTML";

    auto& prefs = app.settingsStore().data();
    prefs.tabLayout = "compact";
    prefs.showFavoritesBar = false;
    prefs.refractiveGlassToolbar = true;
    prefs.refractiveGlassFrost = 0.0f;
    // Match runHeadlessSession's exact 1200x800 Retina renderer size!
    app.setViewport(1200, 800);
    app.openBackgroundTab("https://youtube.com");
    app.openBackgroundTab("https://reddit.com");
    app.selectTab(0);
    app.navigateActiveTab("file://" + page.string());

    auto pump = [&](int n) {
        DrawList dl;
        for (int i = 0; i < n; ++i) {
            app.tick(1.f / 60.f);
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.004, false);
            dl.clear();
            app.buildDrawList(dl, renderer);
            renderer.renderImmediate(dl, false);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    };
    auto capture = [&](const std::string& name) -> bool {
        DrawList dl;
        app.tick(1.f / 60.f);
        app.buildDrawList(dl, renderer);
        const auto p = (shotDir / (name + ".png")).string();
        if (!renderer.captureNextFrameToPNG(p) || !renderer.renderImmediate(dl, true)) {
            std::cerr << "[GlassReflTest] capture failed: " << name << '\n';
            return false;
        }
        return true;
    };
    auto scrollToY = [&](float targetY) {
        // Scroll smoothly in small steps so the live GPU scroll ring captures real rows just like trackpad scrolling!
        app.executeActiveTabJs("window.__targetY=" + std::to_string(targetY) + ";");
        const int steps = 16;
        for (int i = 1; i <= steps; ++i) {
            app.executeActiveTabJs(
                "window.scrollTo(0, window.scrollY + (window.__targetY - window.scrollY) * " +
                std::to_string(float(i) / float(steps)) + ");");
            pump(3);
        }
        app.executeActiveTabJs("window.scrollTo(0, window.__targetY);");
        pump(12);
    };

    // Wait for fixture page to load and paint
    for (int i = 0; i < 60 && app.toolbar().tabs[app.toolbar().selected].title != "GlassReflFixture"; ++i) pump(2);
    if (app.toolbar().tabs[app.toolbar().selected].title != "GlassReflFixture")
        return fail("Fixture page did not load");
    pump(15);

    // 1. Top of page (scrollY = 0)
    if (!capture("01_scroll_0")) return 1;

    // 2. Scroll Octocat & ElfariaKensington directly into top glass reflection zone
    scrollToY(32.f);
    if (!capture("02_octocat_in_glass")) return 1;

    // 3. Scroll Green '<> Code' button right behind the glass toolbar
    scrollToY(148.f);
    if (!capture("03_green_code_in_glass")) return 1;

    // 4. Scroll Google rainbow logo & Languages orange/purple bar right behind the glass toolbar
    scrollToY(240.f);
    if (!capture("04_google_lang_in_glass")) return 1;

    scrollToY(275.f);
    if (!capture("05_lang_bar_in_lip")) return 1;

    // 5. Reverse scroll back UP to Octocat (verify tall GPU ring preserves rows on upward scroll!)
    scrollToY(32.f);
    if (!capture("06_reverse_scroll_octocat")) return 1;

    // 6. Scroll back to 0 (verify clean top bar with zero stale ghosting!)
    scrollToY(0.f);
    if (!capture("07_back_to_top_clean")) return 1;

    // 7. PINCH-TO-ZOOM STRADDLE TORTURE TEST:
    //    Scroll so the rainbow PINCH GLASS OPTICS TEST banner straddles the toolbar seam (y=44pt),
    //    then pinch IN smoothly to ~1.9x -> settle -> second pinch to ~2.5x -> pan while zoomed -> release to 1.0x!
    scrollToY(445.f);
    if (!capture("08a_pre_pinch_straddle")) return 1;
    auto magnify = [&](ScrollPhase phase, float delta, float mx = 600.f, float my = 120.f) {
        auto e = InputEvent::signal(InputEvent::Magnify);
        e.phase = phase;
        e.x = mx;
        e.y = my;
        e.magnification = delta;
        app.onInput(e);
    };
    magnify(ScrollPhase::Began, 0.f);
    pump(3);
    for (int i = 0; i < 16; ++i) {
        magnify(ScrollPhase::Changed, 0.035f);
        pump(2);
    }
    if (!capture("08_pinch_mid_zoom")) return 1;
    magnify(ScrollPhase::Ended, 0.f);
    pump(10);
    if (!capture("09_pinch_settled_zoomed")) return 1;

    // Second pinch while already zoomed (2x -> deeper -> pan -> back to 1x!)
    magnify(ScrollPhase::Began, 0.f, 600.f, 120.f);
    for (int i = 0; i < 8; ++i) {
        magnify(ScrollPhase::Changed, 0.025f, 600.f, 120.f);
        pump(2);
    }
    if (!capture("10_pinch_deeper")) return 1;
    for (int i = 0; i < 32; ++i) {
        magnify(ScrollPhase::Changed, -0.04f, 600.f, 120.f);
        pump(2);
    }
    magnify(ScrollPhase::Ended, 0.f);
    pump(18);
    if (!capture("11_pinch_released_1x")) return 1;

    // 8. Dark band scroll test
    scrollToY(720.f);
    if (!capture("12_dark_band_in_glass")) return 1;

    // 9. Frost slider test (frost = 10pt over Google + Languages!)
    prefs.refractiveGlassFrost = 10.0f;
    scrollToY(240.f);
    if (!capture("13_frost_10pt")) return 1;
    prefs.refractiveGlassFrost = 0.0f;

    // 10. Verify actual rendered pixels on 02_octocat_in_glass and 08_pinch_mid_zoom
    auto checkNotBlank = [&](const std::string& name) -> bool {
        auto img = loadImageFile(shotDir / (name + ".png"));
        if (!img || img.width() < 200 || img.height() < 120) return false;
        auto px = img.pixels();
        // Check that top lip (y=2..24px) has real luminance/color variation (reflected content!)
        int minL = 255, maxL = 0, maxChroma = 0;
        for (int y = 2; y < 26; ++y) {
            for (int x = 100; x < img.width() - 100; ++x) {
                size_t idx = (size_t(y) * size_t(img.width()) + size_t(x)) * 4u;
                int r = px[idx], g = px[idx + 1], b = px[idx + 2];
                int l = (r + g + b) / 3;
                minL = std::min(minL, l);
                maxL = std::max(maxL, l);
                maxChroma = std::max(maxChroma, std::max({r, g, b}) - std::min({r, g, b}));
            }
        }
        std::cout << "[GlassReflTest] " << name << ": topLip luma=" << minL << ".." << maxL
                  << " maxChroma=" << maxChroma << '\n';
        return (maxL - minL) > 15;
    };
    if (!checkNotBlank("02_octocat_in_glass")) return fail("Top lip showed no reflected octocat/text");
    if (!checkNotBlank("03_green_code_in_glass")) return fail("Top lip showed no reflected green button");
    if (!checkNotBlank("08_pinch_mid_zoom")) return fail("Top lip collapsed during pinch-to-zoom");
    if (!checkNotBlank("09_pinch_settled_zoomed")) return fail("Top lip collapsed after pinch settled");

    // 11. FIXED-HEADER REGRESSION SUITE (Reddit Shadow DOM fixed header, pinch release,
    //     GitHub partial-width sticky bar + scrolling column, and JS-transform fixed header).
    auto loadFixtureHtml = [&](const std::string& filename, const std::string& title, const std::string& html) -> bool {
        auto fp = page.parent_path() / filename;
        std::ofstream(fp) << html;
        app.navigateActiveTab("file://" + fp.string());
        for (int i = 0; i < 60 && app.toolbar().tabs[app.toolbar().selected].title != title; ++i) pump(2);
        if (app.toolbar().tabs[app.toolbar().selected].title != title) return false;
        pump(15);
        return true;
    };

    // 11a. Reddit-like Shadow DOM position:fixed header (orange logo + grey search pill + dark avatar)
    const std::string redditHtml = R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><title>RedditFixedFixture</title><style>
*{box-sizing:border-box;margin:0;padding:0;font-family:-apple-system,sans-serif;}
body{background:#ffffff;color:#111;min-height:3000px;}
reddit-header-large{position:fixed;top:0;left:0;right:0;height:56px;display:block;z-index:100;}
.feed{padding:76px 320px 80px;}
.post{height:220px;border-radius:16px;margin-bottom:24px;padding:24px;color:#fff;font-size:28px;font-weight:800;}
</style></head><body>
<reddit-header-large id="rh"></reddit-header-large>
<script>
const rh = document.getElementById('rh');
const sr = rh.attachShadow({mode:'open'});
sr.innerHTML = `<style>
header{height:56px;background:#ffffff;border-bottom:1px solid #e5e7eb;display:flex;align-items:center;justify-content:space-between;padding:0 20px;}
.logo{display:flex;align-items:center;gap:10px;font-size:24px;font-weight:900;color:#FF4500;}
.dot{width:34px;height:34px;border-radius:50%;background:#FF4500;display:inline-block;}
.search{width:460px;height:38px;border-radius:19px;background:#e5ebee;color:#333;display:flex;align-items:center;padding:0 18px;font-weight:600;}
.right{display:flex;align-items:center;gap:14px;}
.create{height:34px;padding:0 14px;border-radius:17px;background:#FF4500;color:#fff;display:flex;align-items:center;font-weight:700;}
.avatar{width:34px;height:34px;border-radius:50%;background:#111827;}
</style><header>
<div class="logo"><span class="dot"></span>reddit</div>
<div class="search">Find anything</div>
<div class="right"><div class="create">+ Create</div><div class="avatar"></div></div>
</header>`;
</script>
<div class="feed">
  <div class="post" style="background:#2563eb">Post 1 — Feed below fixed header</div>
  <div class="post" style="background:#16a34a">Post 2 — Scrolling card</div>
  <div class="post" style="background:#9333ea">Post 3 — Scrolling card</div>
  <div class="post" style="background:#dc2626">Post 4 — Scrolling card</div>
  <div class="post" style="background:#0f172a">Post 5 — Scrolling card</div>
</div>
</body></html>)HTML";
    if (!loadFixtureHtml("reddit_fixed.html", "RedditFixedFixture", redditHtml))
        return fail("Reddit fixed fixture did not load");
    for (float y : {20.f, 55.f, 110.f, 180.f, 260.f}) scrollToY(y);
    if (!capture("14_reddit_fixed_header_scrolled")) return 1;
    {
        auto img = loadImageFile(shotDir / "14_reddit_fixed_header_scrolled.png");
        if (!img) return fail("Missing 14_reddit_fixed_header_scrolled.png");
        auto px = img.pixels();
        int maxOrange = 0, maxDarkDip = 0;
        for (int y = 2; y < 78; ++y) {
            for (int x = 16; x < img.width() - 16; ++x) {
                size_t idx = (size_t(y) * size_t(img.width()) + size_t(x)) * 4u;
                int r = px[idx], g = px[idx + 1], b = px[idx + 2];
                // Exclude toolbar chrome pills (check upper reflection lip y=2..20 and open gaps).
                if (y < 20) {
                    maxOrange = std::max(maxOrange, r - b);
                    maxDarkDip = std::max(maxDarkDip, 255 - (r + g + b) / 3);
                }
            }
        }
        std::cout << "[GlassReflTest] 14_reddit_fixed_header_scrolled: topLip maxOrange=" << maxOrange
                  << " maxDarkDip=" << maxDarkDip << '\n';
        if (maxOrange > 28) return fail("Reddit fixed header orange logo smeared into glass toolbar");
        if (maxDarkDip > 55) return fail("Reddit fixed header dark elements smeared into glass toolbar");
    }

    // 11b. Pinch-to-zoom on Reddit fixed header and release back to 1.0x
    magnify(ScrollPhase::Began, 0.f, 600.f, 200.f);
    pump(3);
    for (int i = 0; i < 12; ++i) { magnify(ScrollPhase::Changed, 0.035f, 600.f, 200.f); pump(2); }
    for (int i = 0; i < 18; ++i) { magnify(ScrollPhase::Changed, -0.04f, 600.f, 200.f); pump(2); }
    magnify(ScrollPhase::Ended, 0.f, 600.f, 200.f);
    pump(18);
    if (!capture("15_reddit_fixed_pinch_release")) return 1;
    {
        auto img = loadImageFile(shotDir / "15_reddit_fixed_pinch_release.png");
        if (!img) return fail("Missing 15_reddit_fixed_pinch_release.png");
        auto px = img.pixels();
        int maxOrange = 0;
        for (int y = 2; y < 20; ++y) {
            for (int x = 16; x < img.width() - 16; ++x) {
                size_t idx = (size_t(y) * size_t(img.width()) + size_t(x)) * 4u;
                maxOrange = std::max(maxOrange, int(px[idx]) - int(px[idx + 2]));
            }
        }
        std::cout << "[GlassReflTest] 15_reddit_fixed_pinch_release: topLip maxOrange=" << maxOrange << '\n';
        if (maxOrange > 28) return fail("Reddit fixed header leaked after pinch-to-zoom release");
    }

    // 11c. Partial-width sticky bar on left (x=0..740px) + scrolling colorful sidebar on right (x=780..1200px)
    const std::string partialStickyHtml = R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><title>PartialStickyFixture</title><style>
*{box-sizing:border-box;margin:0;padding:0;font-family:-apple-system,sans-serif;}
body{background:#ffffff;color:#111;min-height:3000px;}
.grid{display:flex;width:1200px;min-height:2600px;}
.left{width:740px;padding-top:120px;}
.stickyBar{position:sticky;top:0;height:56px;background:#ffffff;border-bottom:1px solid #d1d5db;display:flex;align-items:center;gap:14px;padding:0 24px;}
.redDot{width:34px;height:34px;border-radius:8px;background:#dc2626;}
.stickyTitle{font-size:20px;font-weight:800;color:#111;}
.leftBody{padding:24px;height:2200px;background:#f8fafc;}
.right{width:460px;padding:12px 24px;background:#ffffff;}
.card{height:130px;border-radius:14px;margin-bottom:20px;color:#fff;font-size:24px;font-weight:800;display:flex;align-items:center;justify-content:center;}
</style></head><body>
<div class="grid">
  <div class="left">
    <div class="stickyBar"><div class="redDot"></div><div class="stickyTitle">README &bull; License &bull; Security</div></div>
    <div class="leftBody">Scrolling document below sticky bar...</div>
  </div>
  <div class="right">
    <div class="card" style="background:#2563eb">Languages 1</div>
    <div class="card" style="background:#f59e0b">Languages 2</div>
    <div class="card" style="background:#16a34a">Languages 3</div>
    <div class="card" style="background:#9333ea">Languages 4</div>
    <div class="card" style="background:#0284c7">Languages 5</div>
  </div>
</div>
</body></html>)HTML";
    if (!loadFixtureHtml("partial_sticky.html", "PartialStickyFixture", partialStickyHtml))
        return fail("Partial sticky fixture did not load");
    for (float y : {50.f, 120.f, 180.f, 240.f, 320.f}) scrollToY(y);
    if (!capture("16_partial_sticky_header")) return 1;
    {
        auto img = loadImageFile(shotDir / "16_partial_sticky_header.png");
        if (!img) return fail("Missing 16_partial_sticky_header.png");
        auto px = img.pixels();
        int leftMaxRed = 0, rightMaxChroma = 0;
        for (int y = 2; y < 22; ++y) {
            // Left sticky region (logical x=20..680 -> 2x x=40..1360)
            for (int x = 40; x < std::min(1360, img.width()); ++x) {
                size_t idx = (size_t(y) * size_t(img.width()) + size_t(x)) * 4u;
                leftMaxRed = std::max(leftMaxRed, int(px[idx]) - int(px[idx + 1]));
            }
            // Right scrolling region (logical x=820..1150 -> 2x x=1640..2300)
            for (int x = 1640; x < std::min(2300, img.width()); ++x) {
                size_t idx = (size_t(y) * size_t(img.width()) + size_t(x)) * 4u;
                int r = px[idx], g = px[idx + 1], b = px[idx + 2];
                rightMaxChroma = std::max(rightMaxChroma, std::max({r, g, b}) - std::min({r, g, b}));
            }
        }
        std::cout << "[GlassReflTest] 16_partial_sticky_header: leftMaxRed=" << leftMaxRed
                  << " rightMaxChroma=" << rightMaxChroma << '\n';
        if (leftMaxRed > 32) return fail("Partial sticky bar leaked red smear on the left");
        if (rightMaxChroma < 35) return fail("Right scrolling column stopped reflecting beside partial sticky bar");
    }

    // 11d. Non-DOM JS-transform fixed header (position:absolute + transform:translateY(scrollY))
    const std::string transformFixedHtml = R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><title>TransformFixedFixture</title><style>
*{box-sizing:border-box;margin:0;padding:0;font-family:-apple-system,sans-serif;}
body{background:#ffffff;min-height:3000px;}
#hdr{position:absolute;top:0;left:0;right:0;height:56px;background:#ffffff;border-bottom:1px solid #e5e7eb;display:flex;align-items:center;gap:24px;padding:0 24px;z-index:50;}
.badge{width:96px;height:36px;border-radius:10px;background:#e11d48;}
.content{padding:80px 100px;}
.band{height:160px;margin-bottom:24px;border-radius:12px;background:#1d4ed8;}
</style></head><body>
<div id="hdr"><div class="badge"></div><div class="badge" style="margin-left:auto"></div></div>
<div class="content">
  <div class="band"></div><div class="band" style="background:#059669"></div>
  <div class="band" style="background:#7c3aed"></div><div class="band" style="background:#ea580c"></div>
  <div class="band" style="background:#0f172a"></div>
</div>
<script>
const hdr = document.getElementById('hdr');
addEventListener('scroll', () => { hdr.style.transform = `translateY(${window.scrollY}px)`; });
</script>
</body></html>)HTML";
    if (!loadFixtureHtml("transform_fixed.html", "TransformFixedFixture", transformFixedHtml))
        return fail("Transform fixed fixture did not load");
    for (float y : {24.f, 56.f, 96.f, 148.f, 200.f}) scrollToY(y);
    if (!capture("17_transform_fixed_header")) return 1;
    {
        auto img = loadImageFile(shotDir / "17_transform_fixed_header.png");
        if (!img) return fail("Missing 17_transform_fixed_header.png");
        auto px = img.pixels();
        int maxMagenta = 0;
        for (int y = 2; y < 20; ++y) {
            for (int x = 16; x < img.width() - 16; ++x) {
                size_t idx = (size_t(y) * size_t(img.width()) + size_t(x)) * 4u;
                maxMagenta = std::max(maxMagenta, int(px[idx]) - int(px[idx + 1]));
            }
        }
        std::cout << "[GlassReflTest] 17_transform_fixed_header: topLip maxMagenta=" << maxMagenta << '\n';
        if (maxMagenta > 35) return fail("JS-transform fixed header smeared magenta into glass toolbar");
    }

    // 12. TRANSLUCENT BEHIND-WINDOW-BLUR START PAGE + GLASS OVERLAYS VERIFICATION
    //     Open a fresh Start Page tab (no wallpaper), verify:
    //      - Empty Start Page backdrop outputs alpha=0 (lets macOS NSVisualEffectView shine through)
    //      - Toolbar glass pills, Edit popover, context menu, and scrolled Favorites tiles poll & render cleanly
    //        with proper translucency and bright frosted light/dark tones (no black boxes or opaque slabs)
    {
        auto clickAt = [&](float x, float y, bool right = false) {
            if (right) {
                InputEvent cm = InputEvent::signal(InputEvent::ContextMenu);
                cm.x = x; cm.y = y;
                app.onInput(cm);
                pump(10);
                return;
            }
            InputEvent down = InputEvent::signal(InputEvent::MouseDown);
            down.x = x; down.y = y;
            app.onInput(down);
            pump(2);
            InputEvent up = InputEvent::signal(InputEvent::MouseUp);
            up.x = x; up.y = y;
            app.onInput(up);
            pump(10);
        };
        // Open a new Start Page tab via Cmd+T
        InputEvent newTab = InputEvent::signal(InputEvent::KeyDown);
        newTab.ch = 't';
        newTab.cmd = true;
        app.onInput(newTab);
        pump(12);
        // Dismiss address bar focus if focused
        InputEvent esc = InputEvent::signal(InputEvent::KeyDown);
        esc.keyCode = KeyCode::Escape;
        app.onInput(esc);
        pump(10);

        if (!capture("18_startpage_translucent_light")) return 1;
        {
            auto img = loadImageFile(shotDir / "18_startpage_translucent_light.png");
            if (!img) return fail("Missing 18_startpage_translucent_light.png");
            auto px = img.pixels();
            auto at = [&](int lx, int ly) -> std::array<int, 4> {
                int x = std::clamp(lx * 2, 0, img.width() - 1);
                int y = std::clamp(ly * 2, 0, img.height() - 1);
                size_t i = (size_t(y) * size_t(img.width()) + size_t(x)) * 4u;
                return {px[i], px[i + 1], px[i + 2], px[i + 3]};
            };
            auto bg = at(60, 500);       // Empty Start Page margin
            auto pill = at(115, 26);     // Left toolbar sidebar glass pill
            auto addr = at(810, 26);     // Empty space inside Start Page address pill
            auto rightPill = at(1088, 26); // Empty space inside right Downloads/Share/+/Tabs pill
            auto card = at(500, 540);    // Privacy Report frosted card
            auto compOver = [](const std::array<int, 4>& px4, float d) -> float {
                // loadImageFile returns PremultipliedRGBA8
                float a = px4[3] / 255.f;
                float pr = px4[0] / 255.f;
                return (pr + (1.f - a) * d) * 255.f;
            };
            std::cout << "[GlassReflTest] 18_startpage_translucent_light: bg=("
                      << bg[0] << "," << bg[1] << "," << bg[2] << ",a=" << bg[3] << ") pill=("
                      << pill[0] << "," << pill[1] << "," << pill[2] << ",a=" << pill[3] << ") addr_over227="
                      << int(compOver(addr, 0.892f)) << " right_over227=" << int(compOver(rightPill, 0.892f))
                      << " card=(" << card[0] << "," << card[1] << "," << card[2] << ",a=" << card[3] << ")\n";
            if (bg[3] > 5) return fail("Start Page empty background is not transparent (alpha > 5)");
            if (pill[3] < 40 || pill[3] > 245) return fail("Toolbar pill over translucent Start Page lost translucency");
            if (compOver(addr, 0.892f) < 228.f) return fail("Start Page address pill darkened below behind-window vibrancy");
            if (compOver(rightPill, 0.892f) < 228.f) return fail("Right toolbar pill darkened below behind-window vibrancy");
        }

        // Detached Downloads Popover (GlassPopupPanel via renderPopup!) over translucent Start Page
        app.setDownloadsPopoverOpen(true, true);
        pump(10);
        {
            DrawList dl, popupDl;
            dl.popupTarget = &popupDl;
            dl.popupRoom = 260.f;
            app.tick(1.f / 60.f);
            app.buildDrawList(dl, renderer);
            const auto mainPath = (shotDir / "23a_main_under_downloads.png").string();
            if (!renderer.captureNextFrameToPNG(mainPath) || !renderer.renderImmediate(dl, true))
                return fail("Failed to capture main window under detached Downloads popover");
            if (popupDl.popupFrame.w <= 0.f || popupDl.popupFrame.h <= 0.f)
                return fail("Downloads popover did not detach into popupTarget");
            const auto popPath = (shotDir / "23b_detached_downloads_popup.png").string();
            renderer.captureNextFrameToPNG(popPath);
            renderer.renderPopup(nullptr, popupDl);
            auto popImg = loadImageFile(popPath);
            if (!popImg) return fail("Missing 23b_detached_downloads_popup.png");
            auto px = popImg.pixels();
            auto pat = [&](int x, int y) -> std::array<int, 4> {
                x = std::clamp(x, 0, popImg.width() - 1);
                y = std::clamp(y, 0, popImg.height() - 1);
                size_t i = (size_t(y) * size_t(popImg.width()) + size_t(x)) * 4u;
                return {px[i], px[i + 1], px[i + 2], px[i + 3]};
            };
            auto outer = pat(4, 4);
            auto body = pat(popImg.width() / 2, popImg.height() / 2);
            std::cout << "[GlassReflTest] 23b_detached_downloads_popup: frame=("
                      << popupDl.popupFrame.x << "," << popupDl.popupFrame.y << ","
                      << popupDl.popupFrame.w << "x" << popupDl.popupFrame.h << ") outerA=" << outer[3]
                      << " body=(" << body[0] << "," << body[1] << "," << body[2] << ",a=" << body[3] << ")\n";
            if (outer[3] > 5) return fail("Detached Downloads popover lost transparent exterior around silhouette");
            if (body[3] < 250) return fail("Detached Downloads popover is semi-transparent (sharp content behind would bleed through!)");
            if (body[0] < 180 || body[1] < 180 || body[2] < 180) return fail("Detached Downloads popover rendered dark instead of frosted light glass");
        }
        app.setDownloadsPopoverOpen(false, true);
        pump(8);

        // Open Start Page Edit Popover (glass popover over translucent Start Page!)
        const lg::Rect editR{1200.f - Metrics::kEditBtnRightPad - Metrics::kEditBtnW,
                             800.f - Metrics::kEditBtnBottomPad - Metrics::kEditBtnH,
                             Metrics::kEditBtnW, Metrics::kEditBtnH};
        clickAt(editR.center().x, editR.center().y, false);
        pump(16);
        if (!capture("19_startpage_edit_popover")) return 1;
        {
            auto img = loadImageFile(shotDir / "19_startpage_edit_popover.png");
            if (!img) return fail("Missing 19_startpage_edit_popover.png");
            auto px = img.pixels();
            auto at = [&](int lx, int ly) -> std::array<int, 4> {
                int x = std::clamp(lx * 2, 0, img.width() - 1);
                int y = std::clamp(ly * 2, 0, img.height() - 1);
                size_t i = (size_t(y) * size_t(img.width()) + size_t(x)) * 4u;
                return {px[i], px[i + 1], px[i + 2], px[i + 3]};
            };
            auto bg = at(60, 500);
            auto pop = at(int(editR.center().x - 20), int(editR.y - 175));
            auto compOver = [](const std::array<int, 4>& px4, float d) -> float {
                float a = px4[3] / 255.f;
                float pr = px4[0] / 255.f;
                return (pr + (1.f - a) * d) * 255.f;
            };
            std::cout << "[GlassReflTest] 19_startpage_edit_popover: bgA=" << bg[3]
                      << " pop=(" << pop[0] << "," << pop[1] << "," << pop[2] << ",a=" << pop[3]
                      << ") over227=" << int(compOver(pop, 0.892f)) << " over168=" << int(compOver(pop, 0.659f)) << "\n";
            if (bg[3] > 5) return fail("Edit popover broke Start Page background transparency");
            if (pop[3] < 75 || pop[3] > 220 || compOver(pop, 0.892f) < 230.f || compOver(pop, 0.659f) < 190.f)
                return fail("Edit popover failed to render frosted light glass");
        }
        // Close Edit popover
        clickAt(60.f, 500.f, false);
        pump(10);

        // Open Context Menu via right-click on a Favorite tile on translucent Start Page
        clickAt(290.f, 180.f, true);
        pump(14);
        if (!capture("20_startpage_context_menu")) return 1;
        // Close context menu
        clickAt(60.f, 500.f, false);
        pump(10);

        // Open Sidebar over translucent Start Page (must stay crisp opaque light beside transparent Start Page)
        app.setSidebarOpen(true, true);
        pump(14);
        if (!capture("24_startpage_sidebar_open")) return 1;
        {
            auto img = loadImageFile(shotDir / "24_startpage_sidebar_open.png");
            if (!img) return fail("Missing 24_startpage_sidebar_open.png");
            auto px = img.pixels();
            auto at = [&](int lx, int ly) -> std::array<int, 4> {
                int x = std::clamp(lx * 2, 0, img.width() - 1);
                int y = std::clamp(ly * 2, 0, img.height() - 1);
                size_t i = (size_t(y) * size_t(img.width()) + size_t(x)) * 4u;
                return {px[i], px[i + 1], px[i + 2], px[i + 3]};
            };
            auto sb = at(120, 400);
            auto bg = at(280, 500);
            std::cout << "[GlassReflTest] 24_startpage_sidebar_open: sb=("
                      << sb[0] << "," << sb[1] << "," << sb[2] << ",a=" << sb[3]
                      << ") bgA=" << bg[3] << "\n";
            if (sb[3] < 250 || sb[0] < 200) return fail("Sidebar over translucent Start Page broke opaque light surface");
            if (bg[3] > 5) return fail("Sidebar broke Start Page transparency to its right");
        }
        app.setSidebarOpen(false, true);
        pump(10);

        // Focus Address Bar on translucent Start Page (opens Address Bar Suggestions Popover!)
        app.toolbar().focusAddress();
        pump(14);
        if (!capture("25_startpage_address_popover")) return 1;
        {
            auto img = loadImageFile(shotDir / "25_startpage_address_popover.png");
            if (!img) return fail("Missing 25_startpage_address_popover.png");
            auto px = img.pixels();
            auto at = [&](int lx, int ly) -> std::array<int, 4> {
                int x = std::clamp(lx * 2, 0, img.width() - 1);
                int y = std::clamp(ly * 2, 0, img.height() - 1);
                size_t i = (size_t(y) * size_t(img.width()) + size_t(x)) * 4u;
                return {px[i], px[i + 1], px[i + 2], px[i + 3]};
            };
            auto bg = at(60, 500);
            std::cout << "[GlassReflTest] 25_startpage_address_popover: bgA=" << bg[3] << "\n";
            if (bg[3] > 5) return fail("Address popover broke Start Page background transparency");
        }
        {
            InputEvent esc = InputEvent::signal(InputEvent::KeyDown);
            esc.keyCode = KeyCode::Escape;
            app.onInput(esc);
            pump(10);
        }

        // Scroll Start Page so Favorites flow under the Liquid Glass toolbar
        for (int i = 0; i < 8; ++i) {
            InputEvent sc = InputEvent::signal(InputEvent::Scroll);
            sc.x = 600.f; sc.y = 400.f; sc.dy = -28.f;
            sc.phase = (i == 0) ? ScrollPhase::Began : (i == 7 ? ScrollPhase::Ended : ScrollPhase::Changed);
            app.onInput(sc);
            pump(2);
        }
        pump(8);
        if (!capture("21_startpage_scrolled_under_glass")) return 1;

        // Default macOS Toolbar Mode (non-refractive frost) over scrolled translucent Start Page
        prefs.refractiveGlassToolbar = false;
        pump(10);
        if (!capture("26_startpage_default_toolbar")) return 1;
        prefs.refractiveGlassToolbar = true;
        pump(8);

        // Verify Start Page ALWAYS stays light translucent even when system/app Dark Mode is toggled on
        app.setDarkMode(true, true);
        pump(12);
        if (!capture("22_startpage_always_light")) return 1;
        {
            auto img = loadImageFile(shotDir / "22_startpage_always_light.png");
            if (!img) return fail("Missing 22_startpage_always_light.png");
            auto px = img.pixels();
            auto at = [&](int lx, int ly) -> std::array<int, 4> {
                int x = std::clamp(lx * 2, 0, img.width() - 1);
                int y = std::clamp(ly * 2, 0, img.height() - 1);
                size_t i = (size_t(y) * size_t(img.width()) + size_t(x)) * 4u;
                return {px[i], px[i + 1], px[i + 2], px[i + 3]};
            };
            auto compOver = [](const std::array<int, 4>& px4, float d) -> float {
                float a = px4[3] / 255.f;
                float pr = px4[0] / 255.f;
                return (pr + (1.f - a) * d) * 255.f;
            };
            auto bg = at(60, 500);
            auto pill = at(115, 26);
            std::cout << "[GlassReflTest] 22_startpage_always_light: bgA=" << bg[3]
                      << " pill=(" << pill[0] << "," << pill[1] << "," << pill[2] << ",a=" << pill[3]
                      << ") over227=" << int(compOver(pill, 0.892f)) << "\n";
            if (bg[3] > 5) return fail("Start Page background lost transparency when Dark Mode enabled");
            if (compOver(pill, 0.892f) < 228.f) return fail("Start Page toolbar turned dark (Start Page must always be light)");
        }
        app.setDarkMode(false, true);
        pump(6);
    }

    std::cout << "[GlassReflTest] ALL CAPTURES & CHECKS PASSED -> " << shotDir << '\n';
    return 0;
}

static int exerciseZoomScrollFlicker(SafariumApp& app, const fs::path& page, Renderer& renderer, const fs::path& shotDir) {
    fs::create_directories(shotDir);
    auto fail = [](const char* m) { std::cerr << "[ZoomScrollTest] FAIL: " << m << '\n'; return 1; };
    const std::string html = R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><title>ZoomScrollFixture</title><style>
*{box-sizing:border-box;margin:0;padding:0;font-family:-apple-system,sans-serif;}
body{background:#fff;min-height:3600px;}
.band{height:160px;padding:24px 48px;color:#fff;font-size:32px;font-weight:800;display:flex;align-items:center;}
</style></head><body>
<div class="band" style="background:linear-gradient(90deg,#ef4444,#f59e0b,#10b981,#3b82f6,#8b5cf6)">Band 01 — Top Rainbow</div>
<div class="band" style="background:#1e40af">Band 02 — Deep Blue</div>
<div class="band" style="background:#047857">Band 03 — Emerald Green</div>
<div class="band" style="background:#b91c1c">Band 04 — Crimson Red</div>
<div class="band" style="background:#7c3aed">Band 05 — Vivid Violet</div>
<div class="band" style="background:#d97706">Band 06 — Warm Amber</div>
<div class="band" style="background:#0f172a">Band 07 — Midnight Slate</div>
<div class="band" style="background:#0284c7">Band 08 — Sky Cyan</div>
<div class="band" style="background:#be185d">Band 09 — Magenta Rose</div>
<div class="band" style="background:#15803d">Band 10 — Forest Green</div>
<div class="band" style="background:#4338ca">Band 11 — Indigo</div>
<div class="band" style="background:#c2410c">Band 12 — Burnt Orange</div>
<div class="band" style="background:#0d9488">Band 13 — Teal</div>
<div class="band" style="background:#6d28d9">Band 14 — Purple</div>
<div class="band" style="background:#dc2626">Band 15 — Scarlet</div>
</body></html>)HTML";
    std::ofstream(page) << html;
    auto& prefs = app.settingsStore().data();
    prefs.refractiveGlassToolbar = true;
    prefs.refractiveGlassFrost = 0.0f;
    app.setViewport(1200, 800);
    app.selectTab(0);
    app.navigateActiveTab("file://" + page.string());

    auto pump = [&](int n) {
        DrawList dl;
        for (int i = 0; i < n; ++i) {
            app.tick(1.f / 60.f);
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.004, false);
            dl.clear();
            app.buildDrawList(dl, renderer);
            renderer.renderImmediate(dl, false);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    };
    for (int i = 0; i < 60 && app.toolbar().tabs[app.toolbar().selected].title != "ZoomScrollFixture"; ++i) pump(2);
    if (app.toolbar().tabs[app.toolbar().selected].title != "ZoomScrollFixture") return fail("Fixture did not load");
    pump(15);

    // Pinch zoom IN to ~1.9x
    auto magnify = [&](ScrollPhase phase, float delta) {
        auto e = InputEvent::signal(InputEvent::Magnify);
        e.phase = phase; e.x = 600.f; e.y = 300.f; e.magnification = delta;
        app.onInput(e);
    };
    magnify(ScrollPhase::Began, 0.f); pump(3);
    for (int i = 0; i < 16; ++i) { magnify(ScrollPhase::Changed, 0.038f); pump(2); }
    magnify(ScrollPhase::Ended, 0.f); pump(12);

    // Trackpad scrolling with slight horizontal drift and a mid-gesture reversal.
    int blankFlashes = 0;
    int darkFlips = 0;
    float prevMeanLuma = -1.f;
    int prevDark = -1;
    for (int step = 0; step < 50; ++step) {
        InputEvent sc = InputEvent::signal(InputEvent::Scroll);
        sc.x = 600.f; sc.y = 400.f;
        sc.precise = true;
        sc.dy = (step < 35) ? -42.f : 36.f;
        sc.dx = (step % 4 == 0) ? -6.f : ((step % 4 == 2) ? 6.f : 0.f);
        sc.phase = (step == 0) ? ScrollPhase::Began : (step == 49 ? ScrollPhase::Ended : ScrollPhase::Changed);
        app.onInput(sc);

        for (int sub = 0; sub < 2; ++sub) {
            DrawList dl;
            app.tick(1.f / 60.f);
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.004, false);
            dl.clear();
            app.buildDrawList(dl, renderer);
            const std::string p = (shotDir / ("frame_" + std::to_string(step * 2 + sub) + ".png")).string();
            if (!renderer.captureNextFrameToPNG(p) || !renderer.renderImmediate(dl, true))
                return fail("Could not capture a zoomed scroll frame");
            std::this_thread::sleep_for(std::chrono::milliseconds(6));

            auto img = loadImageFile(p);
            if (!img || img.width() <= 200 || img.height() < 22)
                return fail("Missing or undersized zoomed scroll frame");
            auto px = img.pixels();
            if (px.size() < size_t(img.width()) * 22 * 4)
                return fail("Could not read toolbar pixels");
            // Measure toolbar open band (y=2..18px, x=40..120px left of pills) and color across top lip
            double sumL = 0, sumSq = 0;
            int cnt = 0, maxChroma = 0;
            for (int y = 2; y < 22; ++y) {
                for (int x = 100; x < img.width() - 100; x += 4) {
                    size_t i = (size_t(y) * size_t(img.width()) + size_t(x)) * 4u;
                    int r = px[i], g = px[i + 1], b = px[i + 2];
                    double l = 0.2126 * r + 0.7152 * g + 0.0722 * b;
                    sumL += l; sumSq += l * l; cnt++;
                    maxChroma = std::max(maxChroma, std::max({r, g, b}) - std::min({r, g, b}));
                }
            }
            float meanL = float(sumL / std::max(1, cnt));
            int curDark = dl.toolbarReflections.empty() ? -1 : int(dl.toolbarReflections.front().darkMode);
            const bool isBlankWhite = (meanL > 240.f && maxChroma < 18);
            if (isBlankWhite && step >= 2) ++blankFlashes;
            if (prevDark >= 0 && curDark >= 0 && curDark != prevDark) ++darkFlips;
            if (step % 5 == 0 || isBlankWhite || (prevMeanLuma >= 0 && std::fabs(meanL - prevMeanLuma) > 35.f)) {
                std::cout << "[ZoomScroll] f=" << (step * 2 + sub) << " step=" << step
                          << " meanL=" << int(meanL) << " maxChroma=" << maxChroma
                          << " dark=" << curDark << (isBlankWhite ? " BLANK_FLASH!" : "") << '\n';
            }
            prevMeanLuma = meanL;
            prevDark = curDark;
        }
    }
    std::cout << "[ZoomScroll] Summary: blankFlashes=" << blankFlashes << " darkFlips=" << darkFlips << '\n';
    if (blankFlashes > 0) return fail("Toolbar flashed blank white while scrolling zoomed");
    if (darkFlips) return fail("Zoomed scrolling switched toolbar appearance");

    // (OSR): applyZoomToActiveTab in/out updates top-row toolbar pixels and darkPage in both Glass & Default modes.
    {
        const auto respFile = page.parent_path() / "zoom_osr_responsive.html";
        std::ofstream(respFile) << R"HTML(<!doctype html><html><head><meta charset="utf-8"><title>ZoomRespOSR</title>
<style>
*{margin:0;padding:0}
html,body{background:#ffffff;min-height:200vh}
header{height:60px;background:#ffffff}
@media (max-width:950px){html,body,header{background:#111827}}
@media (min-width:1400px){html,body,header{background:#18181b}}
</style></head><body><header></header></body></html>)HTML";
        app.applyZoomToActiveTab(100);
        app.navigateActiveTab("file://" + respFile.string());
        for (int i = 0; i < 80 && app.toolbar().tabs[app.toolbar().selected].title != "ZoomRespOSR"; ++i) pump(2);
        if (app.toolbar().tabs[app.toolbar().selected].title != "ZoomRespOSR")
            return fail("OSR responsive fixture did not load");
        pump(10);

        auto measureOsrTopLuma = [&](int& outMean) {
            DrawList dl;
            app.tick(1.f / 60.f);
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.004, false);
            app.buildDrawList(dl, renderer);
            const std::string p = (shotDir / "r4_osr_zoom.png").string();
            if (!renderer.captureNextFrameToPNG(p) || !renderer.renderImmediate(dl, true)) return false;
            auto img = loadImageFile(p);
            if (!img || img.width() < 200 || img.height() < 20) return false;
            auto px = img.pixels();
            long long sum = 0;
            for (int x = 0; x < img.width(); ++x) sum += px[(size_t(img.width()) * 8 + size_t(x)) * 4];
            outMean = int(sum / img.width());
            return true;
        };
        auto waitOsrZoomState = [&](bool expectDark, int zoomPct) {
            for (int i = 0; i < 90; ++i) {
                pump(2);
                const auto& slot = app.activeWebSlotForTesting();
                if (app.zoomPercent() != zoomPct || slot.darkPage != expectDark) continue;
                int mean = 0;
                if (measureOsrTopLuma(mean) && (expectDark ? (mean < 110) : (mean > 170))) {
                    return true;
                }
            }
            int mean = -1;
            measureOsrTopLuma(mean);
            std::cerr << "[ZoomScroll] OSR mismatch zoom=" << zoomPct
                      << " expectDark=" << expectDark
                      << " actualDark=" << app.activeWebSlotForTesting().darkPage
                      << " mean=" << mean << '\n';
            return false;
        };
        app.applyZoomToActiveTab(100);
        if (!waitOsrZoomState(false, 100)) return fail("OSR 100% light toolbar check failed");
        app.applyZoomToActiveTab(150);
        if (!waitOsrZoomState(true, 150)) return fail("OSR 150% zoom-in dark toolbar check failed");
        app.applyZoomToActiveTab(200);
        if (!waitOsrZoomState(true, 200)) return fail("OSR 200% zoom-in dark toolbar check failed");
        app.applyZoomToActiveTab(100);
        if (!waitOsrZoomState(false, 100)) return fail("OSR 100% zoom-out light toolbar check failed");
        app.applyZoomToActiveTab(75);
        if (!waitOsrZoomState(true, 75)) return fail("OSR 75% zoom-out dark toolbar check failed");
        app.applyZoomToActiveTab(100);
    }
    return 0;
}

static int exercisePinchPerf(SafariumApp& app, const fs::path& page, Renderer& renderer) {
    auto& prefs = app.settingsStore().data();
    prefs.refractiveGlassToolbar = true;
    prefs.refractiveGlassFrost = 0.0f;
    app.setViewport(1200, 800);
    app.selectTab(0);

    auto measureCase = [&](const char* name, const std::string& html, bool doOvershootInOut) {
        const fs::path caseFile = page.parent_path() / (std::string(name) + ".html");
        std::ofstream(caseFile) << html;
        app.navigateActiveTab("file://" + caseFile.string());
        DrawList dl;
        auto pumpOne = [&](double* buildMsOut = nullptr, double* renderMsOut = nullptr, float* webWOut = nullptr, uint64_t* revOut = nullptr) {
            app.tick(1.f / 120.f);
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.002, false);
            dl.clear();
            auto t0 = std::chrono::steady_clock::now();
            app.buildDrawList(dl, renderer);
            auto t1 = std::chrono::steady_clock::now();
            renderer.renderImmediate(dl, false);
            auto t2 = std::chrono::steady_clock::now();
            if (buildMsOut) *buildMsOut = std::chrono::duration<double, std::milli>(t1 - t0).count();
            if (renderMsOut) *renderMsOut = std::chrono::duration<double, std::milli>(t2 - t1).count();
            if (webWOut || revOut) {
                for (const auto& img : dl.images) {
                    if (img.style.layer == ImageLayer::Backdrop && img.frame.w >= 500.f && img.frame.h >= 400.f && img.image) {
                        if (webWOut) *webWOut = img.frame.w;
                        if (revOut) *revOut = img.image.revision();
                        break;
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(6));
        };
        for (int i = 0; i < 80 && app.toolbar().tabs[app.toolbar().selected].title != name; ++i) pumpOne();
        for (int i = 0; i < 20; ++i) pumpOne();

        auto magnify = [&](ScrollPhase phase, float delta) {
            auto e = InputEvent::signal(InputEvent::Magnify);
            e.phase = phase; e.x = 600.f; e.y = 400.f; e.magnification = delta;
            app.onInput(e);
        };

        double maxBuild = 0, sumBuild = 0, maxRender = 0, sumRender = 0;
        int frames = 0, paints = 0;
        uint64_t lastRev = 0;
        float lastW = 1200.f;
        int overshootStalls = 0;
        int overshootTicks = 0;
        int stallRun = 0, maxStallRun = 0;

        auto stepPinch = [&](const char* stage, int idx, ScrollPhase ph, float delta, bool trackOvershoot) {
            magnify(ph, delta);
            double bm = 0, rm = 0;
            float ww = lastW;
            uint64_t rev = lastRev;
            pumpOne(&bm, &rm, &ww, &rev);
            maxBuild = std::max(maxBuild, bm);
            sumBuild += bm;
            maxRender = std::max(maxRender, rm);
            sumRender += rm;
            ++frames;
            const bool revChanged = (rev != lastRev);
            if (revChanged) ++paints;
            const bool wChanged = std::fabs(ww - lastW) > 0.25f;
            if (trackOvershoot) {
                ++overshootTicks;
                if (!revChanged && !wChanged) {
                    ++overshootStalls;
                    ++stallRun;
                    maxStallRun = std::max(maxStallRun, stallRun);
                } else {
                    stallRun = 0;
                }
            }
            lastRev = rev;
            lastW = ww;
        };

        // 1. Zoom in to ~1.7x
        stepPinch("begin", 0, ScrollPhase::Began, 0.f, false);
        for (int i = 0; i < 25; ++i) stepPinch("zoomIn", i, ScrollPhase::Changed, 0.024f, false);
        // 2. Pinch back in toward 1x and overshoot
        for (int i = 0; i < 40; ++i) stepPinch("toOver", i, ScrollPhase::Changed, -0.022f, doOvershootInOut);
        if (doOvershootInOut) {
            // 3. Pinch out from overshoot back past 1x to ~1.5x
            for (int i = 0; i < 35; ++i) stepPinch("outOver", i, ScrollPhase::Changed, 0.022f, true);
            // 4. Pinch back into overshoot again
            for (int i = 0; i < 35; ++i) stepPinch("reOver", i, ScrollPhase::Changed, -0.022f, true);
        }
        stepPinch("end", 0, ScrollPhase::Ended, 0.f, false);
        for (int i = 0; i < 30; ++i) {
            double bm = 0, rm = 0;
            pumpOne(&bm, &rm);
            maxBuild = std::max(maxBuild, bm);
            sumBuild += bm;
            maxRender = std::max(maxRender, rm);
            sumRender += rm;
            ++frames;
        }
        for (int i = 0; i < 10; ++i) pumpOne();
        std::cout << "[PinchPerf:" << name << "] frames=" << frames
                  << " cefPaints=" << paints
                  << " buildAvgMs=" << (sumBuild / std::max(1, frames))
                  << " buildMaxMs=" << maxBuild
                  << " renderAvgMs=" << (sumRender / std::max(1, frames))
                  << " renderMaxMs=" << maxRender
                  << " overshootStalls=" << overshootStalls << "/" << overshootTicks
                  << " maxStallRun=" << maxStallRun
                  << " title=\"" << app.toolbar().tabs[app.toolbar().selected].title << "\"\n";
    };

    const std::string rafProbeJs = R"JS(
    <script>
    (function(){
      let prev = performance.now(), maxGap = 0, sumGap = 0, count = 0, longFrames = 0;
      const baseTitle = document.title;
      function tick(now) {
        const dt = now - prev; prev = now;
        if (window.visualViewport && (window.visualViewport.scale > 1.01 || count > 0)) {
          if (dt > maxGap) maxGap = dt;
          sumGap += dt; count++;
          if (dt > 24) longFrames++;
          if (count % 8 === 0) {
            document.title = baseTitle + ' rafAvg=' + (sumGap/count).toFixed(1) + ' rafMax=' + maxGap.toFixed(1) + ' long=' + longFrames;
          }
        }
        requestAnimationFrame(tick);
      }
      requestAnimationFrame(tick);
    })();
    </script>)JS";

    // Case 1: Large image viewer (like standalone image / i.redd.it)
    measureCase("ImagePinch",
        "<!doctype html><html><head><title>ImagePinch</title><style>"
        "html,body{margin:0;background:#111;height:100%;display:flex;align-items:center;justify-content:center;}"
        "img{max-width:100vw;max-height:100vh;object-fit:contain;}</style></head><body>"
        "<img id='pic' width='1600' height='1000' src='data:image/svg+xml,"
        "%3Csvg xmlns=%22http://www.w3.org/2000/svg%22 width=%221600%22 height=%221000%22%3E"
        "%3Cdefs%3E%3ClinearGradient id=%22g%22%3E%3Cstop offset=%220%22 stop-color=%22%232563eb%22/%3E"
        "%3Cstop offset=%221%22 stop-color=%22%23db2777%22/%3E%3C/linearGradient%3E%3C/defs%3E"
        "%3Crect width=%221600%22 height=%221000%22 fill=%22url(%23g)%22/%3E"
        "%3Ccircle cx=%22800%22 cy=%22500%22 r=%22320%22 fill=%22%23fff%22 fill-opacity=%220.25%22/%3E%3C/svg%3E'>"
        + rafProbeJs + "</body></html>", true);

    // Case 2: Reddit-like fullscreen shadow-DOM lightbox overlay over a heavy feed
    measureCase("RedditLightbox",
        "<!doctype html><html><head><title>RedditLightbox</title><style>"
        "*{box-sizing:border-box;margin:0;padding:0;}"
        "body{background:#0e1113;color:#fff;font-family:-apple-system,sans-serif;}"
        "header{position:fixed;top:0;left:0;right:0;height:56px;background:#1a1a1b;z-index:10;}"
        ".feed{padding-top:64px;}"
        ".lb{position:fixed;inset:0;background:rgba(0,0,0,0.94);z-index:999;display:flex;align-items:center;justify-content:center;}"
        "</style></head><body><header>Reddit</header><div class='feed' id='feed'></div>"
        "<div class='lb' role='dialog' aria-modal='true' id='lb'></div>"
        "<script>"
        "const feed=document.getElementById('feed');"
        "for(let i=0;i<120;i++){const h=document.createElement('div');h.style.height='180px';const sr=h.attachShadow({mode:'open'});"
        "sr.innerHTML='<div style=\"padding:12px;border-bottom:1px solid #333\"><span>Post '+i+'</span></div>';feed.appendChild(h);}"
        "const lb=document.getElementById('lb');const lsr=lb.attachShadow({mode:'open'});"
        "lsr.innerHTML='<style>:host{display:flex;width:100%;height:100%;align-items:center;justify-content:center;}"
        ".wrap{position:relative;width:100%;height:100%;display:flex;align-items:center;justify-content:center;}"
        "img{max-width:95vw;max-height:95vh;object-fit:contain;}</style>"
        "<div class=\"wrap\"><img width=\"1600\" height=\"1000\" src=\"data:image/svg+xml,"
        "%3Csvg xmlns=%22http://www.w3.org/2000/svg%22 width=%221600%22 height=%221000%22%3E"
        "%3Crect width=%221600%22 height=%221000%22 fill=%22%23047857%22/%3E"
        "%3Ccircle cx=%22800%22 cy=%22500%22 r=%22300%22 fill=%22%23f59e0b%22/%3E%3C/svg%3E\"></div>';"
        "</script>" + rafProbeJs + "</body></html>", true);
    return 0;
}


static bool exerciseFiveFixesVerification(const fs::path& dir, int argc, char** argv) {
    auto fail = [](const std::string& msg) {
        std::cerr << "[Verify5 FAIL] " << msg << "\n";
        return false;
    };

    const uintptr_t winNum = createMacOffscreenTestWindow(1200, 820);
    if (!winNum) return fail("createMacOffscreenTestWindow returned 0");
    struct WinCleanup { uintptr_t h; ~WinCleanup() { destroyMacOffscreenTestWindow(h); lg::clearApplicationMenuBar(); } } cleanup{winNum};

    auto appPtr = std::make_shared<SafariumApp>();
    SafariumApp& app = *appPtr;
    auto& engine = WebEngine::shared();
    if (!engine.initialize(argc, argv, nullptr, &app.privacyEngine(), app.settingsStore().data().downloadsLocation))
        return fail("WebEngine::initialize failed");

    (void)app.configureNativeApplication();
    app.setNativeWindowHandleForTesting(winNum);

    int rc = runHeadlessSession(app, 2, [&](Renderer& renderer) -> int {
        app.setReducedMotion(false);
        app.setDarkMode(false, true);
        app.setViewport(1200, 820);
        app.onInput(InputEvent::signal(InputEvent::FocusGained));
        app.setNativeWindowHandleForTesting(winNum);

        auto pumpFrames = [&](int count, float dt = 1.f / 60.f) {
            for (int i = 0; i < count; ++i) {
                engine.pumpMessageLoop();
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.004, false);
                app.tick(dt);
                DrawList dl;
                app.buildDrawList(dl, renderer);
                dl.backdrop.viewportW = 1200.f;
                dl.backdrop.viewportH = 820.f;
                (void)renderer.renderImmediate(dl, true);
            }
        };

        auto waitForTitlePrefix = [&](const std::string& prefix, int maxSteps = 220, bool waitForLoad = false) -> std::string {
            for (int i = 0; i < maxSteps; ++i) {
                pumpFrames(1);
                const auto& bar = app.toolbar();
                if (bar.selected < 0 || bar.selected >= int(bar.tabs.size())) continue;
                const auto& title = bar.tabs[bar.selected].title;
                if (title.starts_with(prefix) && (!waitForLoad || !app.isActiveWebLoading())) return title;
            }
            return {};
        };

        // =========================================================================
        // 1A) Live SetAsChild keyboard typing ('l','f','k','o','r','e','c','f' + editing keys)
        //     must NEVER zoom/fill/restore/resize NSWindow and must insert exact text.
        // =========================================================================
        const auto inputHtml = dir / "input_keys.html";
        {
            std::ofstream(inputHtml) <<
                "<!doctype html><html><head><title>READY</title></head>"
                "<body style='margin:0;background:#ffffff;padding:40px;'>"
                "<input id='q' autofocus style='width:420px;height:44px;font-size:20px;' />"
                "<script>"
                "const q=document.getElementById('q');"
                "q.focus();"
                "q.addEventListener('input',()=>{document.title='VAL:'+q.value;});"
                "q.addEventListener('keydown',(e)=>{if(e.key==='Enter')document.title='SUBMIT:'+q.value;});"
                "</script></body></html>";
        }
        app.navigateActiveTab("file://" + inputHtml.string());
        if (waitForTitlePrefix("READY").empty())
            return (fail("input_keys.html did not load"), 1);
        if (!app.activeTabHasNativeChildView())
            return (fail("Expected SetAsChild native child view for active tab"), 1);

        // Click inside the <input> using SendMouseEvent
        {
            InputEvent md{};
            md.type = InputEvent::MouseDown;
            md.x = 160.f; md.y = 140.f; md.clickCount = 1;
            app.onInput(md);
            InputEvent mu = md;
            mu.type = InputEvent::MouseUp;
            app.onInput(mu);
            pumpFrames(12);
        }

        const MacTestWindowMetrics m0 = queryMacTestWindowMetrics(winNum);
        if (!m0.visible || m0.zoomed)
            return (fail("Initial offscreen NSWindow metrics invalid"), 1);

        struct KeyStep { unsigned short macKc; char ch; };
        const KeyStep seq[] = {
            {37, 'l'}, {3, 'f'}, {40, 'k'}, {31, 'o'},
            {15, 'r'}, {14, 'e'}, {8, 'c'}, {3, 'f'}
        };
        for (const auto& ks : seq) {
            if (macProbeMenuAndWindowKeyEquivalent(winNum, ks.macKc, ks.ch, false, false))
                return (fail(std::string("Menu/Window keyEquivalent unexpectedly consumed unmodified key '") + ks.ch + "'"), 1);
            InputEvent kev{};
            kev.type = InputEvent::KeyDown;
            kev.keyCode = ks.macKc;
            kev.ch = ks.ch;
            kev.text = std::string(1, ks.ch);
            app.onInput(kev);
            pumpFrames(4);
            const MacTestWindowMetrics cur = queryMacTestWindowMetrics(winNum);
            const float delta = std::abs(cur.x - m0.x) + std::abs(cur.y - m0.y) +
                                std::abs(cur.w - m0.w) + std::abs(cur.h - m0.h);
            if (!cur.visible || cur.zoomed || delta > 0.5f)
                return (fail(std::string("Window zoomed/resized on key '") + ks.ch + "' delta=" + std::to_string(delta)), 1);
        }
        const std::string gotVal = waitForTitlePrefix("VAL:lfkorecf", 120);
        if (gotVal != "VAL:lfkorecf")
            return (fail("Expected VAL:lfkorecf in <input>, got '" + gotVal + "'"), 1);

        // Verify Backspace (51), LeftArrow (123) + insert 'x', and Return (36)
        {
            InputEvent bs{};
            bs.type = InputEvent::KeyDown;
            bs.keyCode = KeyCode::Backspace;
            app.onInput(bs);
            if (waitForTitlePrefix("VAL:lfkorec", 100) != "VAL:lfkorec")
                return (fail("Backspace in SetAsChild <input> did not delete last character"), 1);

            InputEvent left{};
            left.type = InputEvent::KeyDown;
            left.keyCode = KeyCode::LeftArrow;
            app.onInput(left);
            pumpFrames(4);

            InputEvent insX{};
            insX.type = InputEvent::KeyDown;
            insX.keyCode = 7;
            insX.ch = 'x';
            insX.text = "x";
            app.onInput(insX);
            if (waitForTitlePrefix("VAL:lfkorexc", 100) != "VAL:lfkorexc")
                return (fail("LeftArrow + 'x' did not insert before 'c'"), 1);

            InputEvent ret{};
            ret.type = InputEvent::KeyDown;
            ret.keyCode = KeyCode::Return;
            ret.ch = '\r';
            app.onInput(ret);
            if (waitForTitlePrefix("SUBMIT:lfkorexc", 100) != "SUBMIT:lfkorexc")
                return (fail("Return key did not fire Enter keydown in SetAsChild <input>"), 1);
        }
        std::cout << "[Verify5 1A PASS] SetAsChild <input> typed lfkorecf + Backspace/LeftArrow/Return with 0.0pt window frame delta\n";

        // =========================================================================
        // 1B) Live SetAsChild <video> fullscreen enter & exit via click AND 'f' key
        // =========================================================================
        const auto videoHtml = dir / "video_fs.html";
        {
            std::ofstream(videoHtml) <<
                "<!doctype html><html><head><title>VREADY</title></head>"
                "<body style='margin:0;background:#101218;'>"
                "<video id='v' muted playsinline style='position:fixed;left:40px;top:40px;width:480px;height:270px;background:#000;'></video>"
                "<button id='fsbtn' style='position:fixed;left:60px;top:330px;width:220px;height:60px;font-size:18px;'>Fullscreen</button>"
                "<script>"
                "const v=document.getElementById('v');"
                "const c=document.createElement('canvas');c.width=320;c.height=180;"
                "const ctx=c.getContext('2d');"
                "function draw(){ctx.fillStyle='#1d4ed8';ctx.fillRect(0,0,320,180);requestAnimationFrame(draw);}draw();"
                "if(c.captureStream){v.srcObject=c.captureStream(30);v.play().catch(()=>{});}"
                "document.addEventListener('fullscreenchange',()=>{"
                "  document.title=document.fullscreenElement?'FS:ON':'FS:OFF';"
                "});"
                "document.getElementById('fsbtn').addEventListener('click',()=>{"
                "  const b=navigator.userActivation.isActive;"
                "  const t0=performance.now();"
                "  const p=v.requestFullscreen();"
                "  p.catch(err=>{document.title='FSERR:'+err.name+':'+err.message+':b='+b+':a='+navigator.userActivation.isActive+':dt='+Math.round(performance.now()-t0);});"
                "});"
                "window.addEventListener('keydown',(e)=>{"
                "  if(e.key==='f'||e.key==='F'){"
                "    v.requestFullscreen().catch(err=>{document.title='FSERR:'+err.name;});"
                "  }"
                "});"
                "</script></body></html>";
        }
        app.navigateActiveTab("file://" + videoHtml.string());
        if (waitForTitlePrefix("VREADY").empty())
            return (fail("video_fs.html did not load"), 1);
        pumpFrames(20);

        const float webTop = 52.f;
        // Click #fsbtn (at web-local 150, 360 -> window 150, 52+360=412)
        {
            InputEvent md{};
            md.type = InputEvent::MouseDown;
            md.x = 150.f; md.y = webTop + 360.f; md.clickCount = 1;
            app.onInput(md);
            InputEvent mu = md;
            mu.type = InputEvent::MouseUp;
            app.onInput(mu);
        }
        std::string fsTitleClick = waitForTitlePrefix("FS", 120);
        // Background windows can be denied even with user activation. The foreground
        // regression test in scripts/fullscreen/verify_cpp.mjs requires real entry.
        const bool bgDeniedByFocus = fsTitleClick.find("not granted:b=true") != std::string::npos;
        if (!bgDeniedByFocus) {
            if (fsTitleClick != "FS:ON" || !app.hasActiveFullscreenVideoSession())
                return (fail("Click on fullscreen button failed: title='" + fsTitleClick + "' webFs=" + std::to_string(app.hasActiveFullscreenVideoSession())), 1);
            InputEvent esc{};
            esc.type = InputEvent::KeyDown;
            esc.keyCode = KeyCode::Escape;
            app.onInput(esc);
            if (waitForTitlePrefix("FS:OFF", 180) != "FS:OFF")
                return (fail("Escape did not exit video fullscreen after button click"), 1);
            for (int i = 0; i < 240 && app.hasActiveFullscreenVideoSession(); ++i) pumpFrames(1);
            if (app.hasActiveFullscreenVideoSession()) return (fail("Video window did not close"), 1);
        }

        // Focus page via click on video and send 'f', 'r', 'c', 'm' keys directly to the live SetAsChild page!
        const MacTestWindowMetrics preFsKeyWin = queryMacTestWindowMetrics(winNum);
        {
            InputEvent md{};
            md.type = InputEvent::MouseDown;
            md.x = 180.f; md.y = webTop + 140.f; md.clickCount = 1;
            app.onInput(md);
            InputEvent mu = md;
            mu.type = InputEvent::MouseUp;
            app.onInput(mu);
            pumpFrames(10);

            const std::pair<uint32_t, char> probeKeys[] = {{3, 'f'}, {15, 'r'}, {8, 'c'}, {46, 'm'}};
            for (auto [kc, ch] : probeKeys) {
                InputEvent kev{};
                kev.type = InputEvent::KeyDown;
                kev.keyCode = kc;
                kev.ch = ch;
                kev.text = std::string(1, ch);
                app.onInput(kev);
                pumpFrames(6);
            }
        }
        const MacTestWindowMetrics postFsKeyWin = queryMacTestWindowMetrics(winNum);
        const float fsWinDelta = std::abs(postFsKeyWin.x - preFsKeyWin.x) +
                                 std::abs(postFsKeyWin.y - preFsKeyWin.y) +
                                 std::abs(postFsKeyWin.w - preFsKeyWin.w) +
                                 std::abs(postFsKeyWin.h - preFsKeyWin.h);
        if (postFsKeyWin.zoomed || !postFsKeyWin.visible || fsWinDelta > 0.5f)
            return (fail("Pressing f/r/c/m on live video page mutated host NSWindow! delta=" + std::to_string(fsWinDelta)), 1);
        if (!bgDeniedByFocus) {
            if (waitForTitlePrefix("FS:ON", 120) != "FS:ON" || !app.hasActiveFullscreenVideoSession())
                return (fail("F did not enter video fullscreen"), 1);
            InputEvent esc{};
            esc.type = InputEvent::KeyDown;
            esc.keyCode = KeyCode::Escape;
            app.onInput(esc);
            if (waitForTitlePrefix("FS:OFF", 180) != "FS:OFF")
                return (fail("Escape did not exit video fullscreen after F"), 1);
            for (int i = 0; i < 240 && app.hasActiveFullscreenVideoSession(); ++i) pumpFrames(1);
            if (app.hasActiveFullscreenVideoSession()) return (fail("Video window did not close after F"), 1);
            std::cout << "[Verify5 1B PASS] Video fullscreen via click and F\n";
        } else {
            std::cout << "[Verify5 1B SKIP] Background window denied fullscreen, verified input and window bounds only\n";
        }

        // =========================================================================
        // 2) Light-Mode Context Menu optical lift + preserved live-glass transparency
        //    + live SetAsChild webpage backdrop present in DrawList for sceneCur blur
        // =========================================================================
        {
            DrawList liveDl;
            app.buildDrawList(liveDl, renderer);
            bool hasBackdropWebImage = false;
            for (const auto& ic : liveDl.images) {
                if (ic.style.layer == ImageLayer::Backdrop && ic.image) {
                    hasBackdropWebImage = true;
                    break;
                }
            }
            if (!hasBackdropWebImage)
                return (fail("SetAsChild resting DrawList omitted slot.frame Backdrop image needed for context menu glass blur"), 1);

            ElementContext mctx{};
            mctx.darkMode = false;
            mctx.vpW = 1200.f;
            mctx.vpH = 820.f;
            DrawList menuScene;
            menuScene.backdrop.darkMode = 0;
            menuScene.backdrop.viewportW = 1200.f;
            menuScene.backdrop.viewportH = 820.f;
            // Dark colorful two-tone media backdrop: deep navy-cyan left vs deep crimson-amber right
            menuScene.backdropRects.push_back(makeRectCmd(mctx, {0.f, 0.f, 600.f, 820.f}, 0.f, Vec4::rgba(0.07f, 0.22f, 0.44f, 1.f)));
            menuScene.backdropRects.push_back(makeRectCmd(mctx, {600.f, 0.f, 600.f, 820.f}, 0.f, Vec4::rgba(0.46f, 0.16f, 0.22f, 1.f)));
            ContextMenu cm;
            cm.open({490.f, 120.f}, {
                {"Open Image in New Tab", 1},
                {"Open Image in New Window", 2},
                {},
                {"Save Image As…", 3},
                {"Copy Image", 4},
                {},
                {"Inspect Element", 5}
            }, 1200.f, 820.f);
            cm.draw(mctx, menuScene, &renderer);
            const auto menuPng = dir / "verify_context_menu_bright.png";
            if (!renderer.captureNextFrameToPNG(menuPng.string()) || !renderer.renderImmediate(menuScene, true))
                return (fail("Failed capturing light context menu over dark two-tone media"), 1);
            const Image captured = loadImageFile(menuPng);
            if (!captured) return (fail("Failed decoding verify_context_menu_bright.png"), 1);
            auto sampleRGB = [&](float lx, float ly) {
                const int px = std::clamp(int(lx * captured.width() / 1200.f), 0, captured.width() - 1);
                const int py = std::clamp(int(ly * captured.height() / 820.f), 0, captured.height() - 1);
                const uint8_t* p = captured.pixels().data() + (size_t(py) * size_t(captured.width()) + size_t(px)) * 4u;
                return std::array<int, 3>{int(p[0]), int(p[1]), int(p[2])};
            };
            // Menu starts at x=490, width ~220 -> spans across x=600 split (left sample x=545, right sample x=655, y=195)
            const auto leftRGB = sampleRGB(545.f, 195.f);
            const auto rightRGB = sampleRGB(655.f, 195.f);
            const double leftLum = 0.299 * leftRGB[0] + 0.587 * leftRGB[1] + 0.114 * leftRGB[2];
            const double rightLum = 0.299 * rightRGB[0] + 0.587 * rightRGB[1] + 0.114 * rightRGB[2];
            const int colorSwing = (leftRGB[2] - leftRGB[0]) - (rightRGB[2] - rightRGB[0]);
            std::cout << "[Verify5 2] Menu leftRGB=(" << leftRGB[0] << "," << leftRGB[1] << "," << leftRGB[2]
                      << ") lum=" << leftLum << " rightRGB=(" << rightRGB[0] << "," << rightRGB[1] << "," << rightRGB[2]
                      << ") lum=" << rightLum << " colorSwing=" << colorSwing << "\n";
            if (leftLum < 95.0 || rightLum < 95.0)
                return (fail("Light context menu over dark media is too dark"), 1);
            if (colorSwing < 20)
                return (fail("Light context menu lost live glass color transmission across two-tone backdrop"), 1);
        }

        // =========================================================================
        // 3) Closing a live SetAsChild tab MUST NOT hide or close host NSWindow
        // =========================================================================
        {
            const auto tabA = dir / "tab_a.html";
            const auto tabB = dir / "tab_b.html";
            const auto tabC = dir / "tab_c.html";
            std::ofstream(tabA) << "<!doctype html><title>TabA</title><body>A</body>";
            std::ofstream(tabB) << "<!doctype html><title>TabB</title><body>B</body>";
            std::ofstream(tabC) << "<!doctype html><title>TabC</title><body>C</body>";

            app.navigateActiveTab("file://" + tabA.string());
            if (waitForTitlePrefix("TabA").empty()) return (fail("TabA load failed"), 1);
            app.toolbar().newTab();
            app.navigateActiveTab("file://" + tabB.string());
            if (waitForTitlePrefix("TabB").empty()) return (fail("TabB load failed"), 1);
            app.toolbar().newTab();
            app.navigateActiveTab("file://" + tabC.string());
            if (waitForTitlePrefix("TabC").empty()) return (fail("TabC load failed"), 1);

            if (app.toolbar().tabs.size() != 3 || !app.activeTabHasNativeChildView())
                return (fail("Expected 3 live SetAsChild tabs before closeTab"), 1);

            app.closeTab(2);
            pumpFrames(45);
            const MacTestWindowMetrics afterClose = queryMacTestWindowMetrics(winNum);
            if (!afterClose.visible || app.toolbar().tabs.size() != 2)
                return (fail("Closing a live SetAsChild tab hid/closed NSWindow or wrong tab count! visible=" +
                             std::to_string(afterClose.visible)), 1);
            std::cout << "[Verify5 3 PASS] Closing live SetAsChild tab kept NSWindow visible (tabs=2)\n";
        }

        // =========================================================================
        // 4) Recently Closed & Reopen Last Closed Tab / Window / Tab Group + Shift+Cmd+T
        // =========================================================================
        {
            // Verify NSMenu Shift+Cmd+T uppercase keyEquivalent == "T"
            std::string menuTitle, keyEq;
            bool hasShiftCmd = false, menuEnabled = false;
            if (!macVerifyReopenMenuItemShortcut(menuTitle, keyEq, hasShiftCmd, menuEnabled))
                return (fail("Could not find Reopen Last Closed menu item in NSApp.mainMenu"), 1);
            if (keyEq != "T" || !hasShiftCmd || !menuEnabled)
                return (fail("Shift+Cmd+T shortcut malformed: title='" + menuTitle + "' keyEq='" + keyEq +
                             "' shiftCmd=" + std::to_string(hasShiftCmd) + " enabled=" + std::to_string(menuEnabled)), 1);

            // 4a) Reopen single closed tab with Back/Forward history
            const auto urlA = "file://" + (dir / "tab_a.html").string();
            const auto urlB = "file://" + (dir / "tab_b.html").string();
            const auto urlC = "file://" + (dir / "tab_c.html").string();
            app.clearRecentlyClosed();
            app.toolbar().newTab();
            const int hIdx = app.toolbar().selected;
            auto waitForPage = [&](const std::string& title) {
                return waitForTitlePrefix(title, 220, true) == title;
            };
            app.navigateActiveTab(urlA);
            if (!waitForPage("TabA")) return (fail("History setup failed to load TabA"), 1);
            app.navigateActiveTab(urlB);
            if (!waitForPage("TabB")) return (fail("History setup failed to load TabB"), 1);
            app.navigateActiveTab(urlC);
            if (!waitForPage("TabC")) return (fail("History setup failed to load TabC"), 1);
            app.toolbar().onAction(BrowserToolbar::Action::Back, -1);
            if (!waitForPage("TabB") || !app.toolbar().canGoForward)
                return (fail("Back did not return to TabB with forward history"), 1);
            app.closeTab(hIdx);
            pumpFrames(20);
            if (app.browserProfile()->recentlyClosedEntries.empty() ||
                !app.reopenLastClosedTab())
                return (fail("reopenLastClosedTab failed for single tab"), 1);
            if (!app.toolbar().canGoBack || !app.toolbar().canGoForward)
                return (fail("Reopened single tab lost Back/Forward history"), 1);

            if (!waitForPage("TabB")) return (fail("Reopened tab did not load TabB"), 1);
            app.toolbar().onAction(BrowserToolbar::Action::Forward, -1);
            if (!waitForPage("TabC")) return (fail("Reopened tab failed to navigate forward to TabC"), 1);
            app.toolbar().onAction(BrowserToolbar::Action::Back, -1);
            if (!waitForPage("TabB")) return (fail("Reopened tab failed to navigate back to TabB"), 1);

            // 4b) Closing a multi-tab window records Kind::Window, updates menu title to
            //     "Reopen Last Closed Window", supports sub-tab reopen AND full window reopen
            {
                auto profile = app.browserProfile();
                const bool savedLifecycle = profile->nativeLifecycle;
                profile->nativeLifecycle = false; // headless multi-tab restore into target for deterministic verification
                {
                    SafariumApp win2(false, profile);
                    win2.navigateActiveTab(urlA, "WindowOne");
                    win2.toolbar().newTab();
                    win2.navigateActiveTab(urlB, "WindowTwo");
                    win2.toolbar().newTab();
                    win2.navigateActiveTab(urlC, "WindowThree");
                    win2.onWindowClosed();
                }
                profile->nativeLifecycle = savedLifecycle;
                lg::refreshApplicationMenuBar();
                if (profile->recentlyClosedEntries.empty() ||
                    profile->recentlyClosedEntries.front().kind != RecentlyClosedEntry::Kind::Window ||
                    profile->recentlyClosedEntries.front().tabs.size() != 3)
                    return (fail("Closing 3-tab window did not record Kind::Window with 3 tabs"), 1);
                if (!macVerifyReopenMenuItemShortcut(menuTitle, keyEq, hasShiftCmd, menuEnabled) ||
                    menuTitle != "Reopen Last Closed Window" || !menuEnabled)
                    return (fail("Expected menu title 'Reopen Last Closed Window', got '" + menuTitle + "'"), 1);

                // Pick individual sub-tab #1 ("WindowTwo") from that closed window
                const size_t beforeSub = app.toolbar().tabs.size();
                if (!SafariumApp::reopenProfileClosedEntry(profile, 0, 1, &app) ||
                    app.toolbar().tabs.size() != beforeSub + 1 ||
                    app.toolbar().tabs[app.toolbar().selected].address != urlB)
                    return (fail("Reopening individual sub-tab from closed window failed"), 1);

                // Reopen remaining 2-tab window entry into a clean target
                profile->nativeLifecycle = false;
                SafariumApp restoredTarget(false, profile);
                const bool reopenedWin = SafariumApp::reopenProfileClosedEntry(profile, 0, -1, &restoredTarget);
                profile->nativeLifecycle = savedLifecycle;
                if (!reopenedWin || restoredTarget.toolbar().tabs.size() != 2 ||
                    restoredTarget.toolbar().tabs[0].address != urlA ||
                    restoredTarget.toolbar().tabs[1].address != urlC)
                    return (fail("Reopening closed multi-tab window failed"), 1);
            }

            // 4c) Deleting a Tab Group records Kind::TabGroup ("Reopen Last Closed Tab Group") and restores full group
            {
                const int gIdx = app.createTabGroup("Research");
                if (gIdx <= 0 || !app.switchTabGroup(gIdx))
                    return (fail("Creating/switching to Research Tab Group failed"), 1);
                app.navigateActiveTab(urlA, "TabA");
                waitForTitlePrefix("TabA");
                app.toolbar().newTab();
                app.navigateActiveTab(urlC, "TabC");
                waitForTitlePrefix("TabC");
                const size_t groupsBeforeDelete = app.tabGroupStore().groups().size();
                if (!app.deleteTabGroup(gIdx) || app.tabGroupStore().groups().size() != groupsBeforeDelete - 1)
                    return (fail("deleteTabGroup failed"), 1);
                if (!macVerifyReopenMenuItemShortcut(menuTitle, keyEq, hasShiftCmd, menuEnabled) ||
                    menuTitle != "Reopen Last Closed Tab Group" || !menuEnabled)
                    return (fail("Expected 'Reopen Last Closed Tab Group', got '" + menuTitle + "'"), 1);
                if (!app.reopenLastClosedTab() ||
                    app.tabGroupStore().groups().size() != groupsBeforeDelete ||
                    app.tabGroupStore().groups()[app.activeTabGroupIndex()].name != "Research" ||
                    app.toolbar().tabs.size() != 2)
                    return (fail("Reopening deleted Tab Group failed"), 1);
                app.switchTabGroup(0);
            }
            std::cout << "[Verify5 4 PASS] Recently Closed + Shift+Cmd+T restored single tab, multi-tab window, sub-tab, and Tab Group\n";
        }

        // =========================================================================
        // 5) Top Pull-to-Refresh & Rubber Banding preserve toolbar header color
        //    while keeping the overshoot gap below the toolbar pure pageBg!
        // =========================================================================
        {
            app.settingsStore().data().refractiveGlassToolbar = false;
            const auto headerHtml = dir / "blue_header.html";
            std::ofstream(headerHtml) <<
                "<!doctype html><html><head><title>BLUEHDR</title><style>"
                "html,body{margin:0;padding:0;background:#ffffff;height:2600px;}"
                "header{height:140px;background:#1a4d8f;width:100%;}"
                "</style></head><body><header></header><div>Body</div></body></html>";
            app.navigateActiveTab("file://" + headerHtml.string());
            if (waitForTitlePrefix("BLUEHDR").empty())
                return (fail("blue_header.html did not load"), 1);

            // The window background can precede the page and toolbar fills.
            // Find the toolbar by its bounds so an extra backdrop doesn't shift the sample.
            auto toolbarIndex = [](const DrawList& dl) {
                for (size_t i = 1; i < dl.backdropRects.size(); ++i) {
                    const auto& rect = dl.backdropRects[i];
                    if (rect.y == 0.f && rect.w >= 1100.f && rect.h >= 40.f && rect.h < 820.f)
                        return i;
                }
                return dl.backdropRects.size();
            };
            Vec4 restChrome{};
            bool gotBlueChrome = false;
            for (int step = 0; step < 90; ++step) {
                pumpFrames(2);
                DrawList dl;
                app.buildDrawList(dl, renderer);
                const auto index = toolbarIndex(dl);
                if (index == dl.backdropRects.size()) continue;
                const auto& cr = dl.backdropRects[index];
                if (cr.h <= 56.f && cr.fillColor.z > 0.42f && cr.fillColor.x < 0.25f) {
                    restChrome = cr.fillColor;
                    gotBlueChrome = true;
                    break;
                }
            }
            if (!gotBlueChrome)
                return (fail("Resting toolbar did not sample deep-blue #1a4d8f header color"), 1);

            // Drive downward trackpad scroll at top (scrollY == 0) to engage pull-to-refresh & top rubber-band overscroll
            auto sendScroll = [&](ScrollPhase phase, float dy) {
                auto sev = InputEvent::signal(InputEvent::Scroll);
                sev.x = 600.f;
                sev.y = 320.f;
                sev.dy = dy;
                sev.phase = phase;
                sev.precise = true;
                app.onInput(sev);
            };
            sendScroll(ScrollPhase::Began, 18.f);
            for (int i = 0; i < 8; ++i) {
                sendScroll(ScrollPhase::Changed, 28.f);
                app.tick(1.f / 60.f);
            }

            DrawList overDl;
            app.buildDrawList(overDl, renderer);
            if (overDl.underlayPunchoutRect.w <= 0.f ||
                overDl.underlayPunchoutRect.y <= 54.f)
                return (fail("Top overscroll did not shift SetAsChild punchout downward"), 1);
            const auto chromeIndex = toolbarIndex(overDl);
            if (chromeIndex == overDl.backdropRects.size())
                return (fail("Missing toolbar backdrop during top overscroll"), 1);

            const auto& pageRect = overDl.backdropRects[chromeIndex - 1];
            const auto& chromeRect = overDl.backdropRects[chromeIndex];
            const float colorDiff = std::abs(chromeRect.fillColor.x - restChrome.x) +
                                    std::abs(chromeRect.fillColor.y - restChrome.y) +
                                    std::abs(chromeRect.fillColor.z - restChrome.z);
            std::cout << "[Verify5 5] restChrome=(" << restChrome.x << "," << restChrome.y << "," << restChrome.z
                      << ") overscrollChrome=(" << chromeRect.fillColor.x << "," << chromeRect.fillColor.y << "," << chromeRect.fillColor.z
                      << ") chromeH=" << chromeRect.h << " punchY=" << overDl.underlayPunchoutRect.y
                      << " pageBg=(" << pageRect.fillColor.x << "," << pageRect.fillColor.y << "," << pageRect.fillColor.z << ")\n";
            if (colorDiff > 0.03f)
                return (fail("Toolbar color changed during top pull-to-refresh / rubber banding! diff=" + std::to_string(colorDiff)), 1);
            if (chromeRect.h > 53.f)
                return (fail("Toolbar chrome backdrop bled below toolbar into overshoot gap! h=" + std::to_string(chromeRect.h)), 1);
            if (pageRect.fillColor.x < 0.95f || pageRect.fillColor.y < 0.95f || pageRect.fillColor.z < 0.95f)
                return (fail("Overshoot gap pageBg was not pure white #ffffff"), 1);

            sendScroll(ScrollPhase::Ended, 0.f);
            std::cout << "[Verify5 5 PASS] Toolbar color preserved 1:1 during top pull-to-refresh & rubber banding while overshoot gap stayed pure pageBg\n";
        }

        return 0;
    });

    app.closeWebTabs();
    engine.shutdown();
    return rc == 0;
}

// Exercise the AppKit child, where live pixels and the last captured preview
// can disagree and a presentation resize can unintentionally reflow the DOM.
static bool renderTabPreviews(SafariumApp& app, Renderer& renderer, const fs::path& dir) {
    fs::create_directories(dir);
    ElementContext ctx{};
    ctx.vpW = 660; ctx.vpH = 300;
    ctx.darkMode = true;
    auto scene = [&] {
        DrawList frame;
        frame.backdrop.viewportW = ctx.vpW;
        frame.backdrop.viewportH = ctx.vpH;
        return frame;
    };
    auto capture = [&](const DrawList& frame, const char* name) {
        renderer.resize(int(ctx.vpW * 2), int(ctx.vpH * 2), 2);
        return renderer.captureNextFrameToPNG((dir / name).string()) && renderer.renderImmediate(frame, true);
    };
    // Two identical Start Page thumbnails with different live content below.
    auto cards = scene();
    for (int i : {0, 1}) {
        cards.backdropRects.push_back(makeRectCmd(ctx, {330.f * i, 0, 330, 300}, 0,
                                                  Vec4::hex(i ? 0xf26b42 : 0x2394ed)));
        app.toolbar().drawPreviewCard(ctx, cards, renderer, 0, {36.f + i*312, 38, 276, 224});
    }
    if (cards.glassOverlay.size() != 2 || !capture(cards, "cards.png")) return false;
    auto image = loadImageFile(dir / "cards.png");
    if (!image) return false;
    auto pixel = [&](int x, int y) {
        return int(image.pixels()[(size_t(y * 2) * image.width() + x * 2) * 4]);
    };
    if (std::abs(pixel(252, 232) - pixel(564, 232)) < 10 ||
        std::abs(pixel(252, 120) - pixel(564, 120)) > 3) return false;

    // A dark webpage with blackBackdrop must keep the hover preview card in dark mode.
    {
        auto darkCtx = ctx;
        darkCtx.darkMode = true;
        darkCtx.blackBackdrop = true;
        auto darkCard = scene();
        darkCard.backdropRects.push_back(makeRectCmd(darkCtx, {0, 0, 660, 300}, 0, Vec4::hex(0x0f0f0f)));
        app.toolbar().drawPreviewCard(darkCtx, darkCard, renderer, 0, {36, 38, 276, 224});
        bool whiteTitle = false;
        for (const auto& text : darkCard.texts)
            if (text.tier == 2 && text.text == "Start Page" && text.color.x > .8f) whiteTitle = true;
        if (darkCard.glassOverlay.empty() || darkCard.glassOverlay.back().darkMode == 0u || !whiteTitle) {
            std::cerr << "Dark preview card lost dark mode on blackBackdrop\n";
            return false;
        }
    }

    BrowserToolbar bar;
    bar.tabs = {{"A long page title that wraps across three lines in the active address field preview",
                 "https://www.example.org/articles/example"}};
    bar.layout(ctx.vpW, ctx.vpH);
    const auto center = bar.tabRect(0).center();
    auto move = InputEvent::signal(InputEvent::MouseMove);
    move.x = center.x; move.y = center.y;
    bar.input(move);
    bar.tick(.7f);
    // Change appearance while the pointer stays over the same active tab.
    for (bool dark : {true, false}) {
        auto appearance = ctx;
        appearance.darkMode = dark;
        auto active = scene();
        active.backdropRects.push_back(makeRectCmd(ctx, {0,0,660,120}, 0, Vec4::hex(dark ? 0x171819 : 0xeeeeee)));
        active.backdropRects.push_back(makeRectCmd(ctx, {0,120,660,180}, 0, Vec4::hex(dark ? 0x3c3f44 : 0xffffff)));
        // The page can force a toolbar appearance opposite the window.
        bar.draw(appearance, active, renderer, nullptr, !dark);
        int labels = 0;
        bool domain = false;
        for (const auto& text : active.texts) {
            if (text.tier != 2 || text.y < 50) continue;
            ++labels;
            if (text.text == "example.org") domain = true;
            if ((text.color.x > .5f) != dark) return false;
        }
        if (!capture(active, dark ? "address.png" : "address-light.png") ||
            !bar.addressPreviewVisible() || labels != 4 || !domain || active.glassOverlay.empty() ||
            (active.glassOverlay.back().maxLuma < .5f) != dark) return false;
    }

    // Sample the flat face away from the favicon, text and bevel on a dark page.
    ctx.vpW = 1080; ctx.vpH = 96;
    const auto background = Vec4::hex(0x17191a);
    BrowserToolbar tabs;
    tabs.tabs = {{"First", "https://first.example"}, {"Example", "https://example.org"},
                 {"Other", "https://other.example"}};
    tabs.selected = 1;
    tabs.layout(ctx.vpW, ctx.vpH);
    for (bool frosted : {false, true}) {
        ctx.frostedToolbar = frosted;
        auto frame = scene();
        frame.backdropRects.push_back(makeRectCmd(ctx, {0,0,ctx.vpW,ctx.vpH}, 0, background));
        const auto tint = frosted ? DefaultToolbarReflection::tint(background, true) : Vec4::hex(0x1c1c1e, .10f);
        drawToolbarBackdrop(ctx, frame, {0,0,ctx.vpW,52}, !frosted, 6.f, tint, 1.f);
        tabs.draw(ctx, frame, renderer);
        const char* name = frosted ? "dark-default.png" : "dark-glass.png";
        if (!capture(frame, name)) return false;
        auto shot = loadImageFile(dir / name);
        if (!shot) return false;
        const auto rect = tabs.tabRect(tabs.selected);
        const auto pos = (size_t(rect.center().y * 2) * shot.width() + size_t((rect.x + 32) * 2)) * 4;
        const auto rgb = shot.pixels().subspan(pos, 3);
        if (std::abs(int(rgb[0]) - 54) > 3 || std::abs(int(rgb[1]) - 56) > 3 || std::abs(int(rgb[2]) - 57) > 3) {
            std::cerr << name << " expected #363839, saw " << int(rgb[0]) << "," << int(rgb[1]) << "," << int(rgb[2]) << '\n';
            return false;
        }
    }
    return true;
}

void sendScrollKey(SafariumApp&, const InputEvent&, bool repeat);
bool checkMacWheelDistances();
bool dropTextInMacWebView(uintptr_t handle, const std::string& text, int x, int y);
int exerciseMacToolbarDrag(SafariumApp& app, Renderer& renderer, const std::string& dirStr);

static int exerciseNativeGestures(SafariumApp& app, Renderer& renderer, const fs::path& dir) {
    using namespace std::chrono_literals;
    auto fail = [](const char* message) { std::cerr << "Native gestures: " << message << '\n'; return 1; };
    app.settingsStore().data().refractiveGlassToolbar = false;
    Vec4 chrome{};
    app.setViewport(1200, 800);
    auto drawFrame = [&] {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, .005, false);
        app.tick(.01f);
        DrawList frame;
        app.buildDrawList(frame, renderer);
        std::this_thread::sleep_for(5ms);
        if (app.toolbar().nativeToolbarBackdrop) {
            const auto tint = macToolbarForTesting(app.nativeWindowHandleForTesting());
            chrome = Vec4::rgba(tint.r, tint.g, tint.b, tint.alpha);
        } else {
            for (const auto& rect : frame.backdropRects)
                if (rect.y == 0 && rect.w == 1200 && rect.h > 40 && rect.h <= 56)
                    chrome = rect.fillColor;
        }
        return frame;
    };
    auto draw = [&] { return drawFrame().underlayPunchoutRect; };
    auto nativeTint = [&] { return macToolbarForTesting(app.nativeWindowHandleForTesting()); };
    auto liveInset = [&](const DrawList& frame) {
        const auto& slot = app.activeWebSlotForTesting();
        const auto& clip = frame.underlayPunchoutRect;
        return slot.tab && slot.tab->nativeTopContentInset() == Metrics::kToolbarHeight &&
            app.toolbar().nativeToolbarBackdrop && clip.y == 0 && clip.w == 1200 && clip.bottom() == 800 &&
            // A solid Metal scene under the lenses blocks page color even
            // when the native backdrop is visible between the controls.
            std::none_of(frame.backdropRects.begin(), frame.backdropRects.end(), [](const auto& rect) {
                return rect.y <= 0 && rect.w >= 1199 && rect.h >= 40 && rect.fillColor.w >= .99f;
            }) &&
            std::none_of(frame.images.begin(), frame.images.end(), [](const auto& cmd) {
                return cmd.style.layer == ImageLayer::Backdrop && cmd.frame.y < Metrics::kToolbarHeight &&
                       cmd.frame.w >= 1199 && cmd.frame.h <= Metrics::kToolbarHeight;
            });
    };
    // Page.captureScreenshot includes the inset before Safarium crops the
    // preview. Inspect those compositor pixels independently of Metal.
    auto compositor = [&]() -> Image {
        auto result = std::make_shared<std::optional<Image>>();
        app.activeWebSlotForTesting().tab->captureLiveFrameFast([result](auto surface, int, int) {
            const auto data = surface ? macNavigationData(*surface) : nullptr;
            *result = data ? loadImage(*data) : Image{};
        });
        for (int i = 0; !*result && i < 150; ++i) draw();
        return result->value_or(Image{});
    };
    auto title = [&] { return app.toolbar().tabs.at(app.toolbar().selected).title; };
    auto until = [&](const char* expected, int frames = 300) {
        for (int i = 0; i < frames; ++i)
            if (draw().w == 1200 && !app.isActiveWebLoading() && title() == expected) return true;
        std::cerr << "Expected " << expected << ", saw " << title() << '\n';
        return false;
    };
    auto gesture = [&](InputEvent::Type type, ScrollPhase phase, float value, float dy = 0) {
        auto e = InputEvent::signal(type);
        e.x = 630; e.y = 590; e.precise = true; e.phase = phase;
        e.dy = dy;
        if (type == InputEvent::Magnify) e.magnification = value;
        else e.dx = value;
        app.onInput(e);
        if (type == InputEvent::Scroll && phase == ScrollPhase::Began) {
            // Check the first presentation before pumping async screenshot replies.
            DrawList frame;
            app.buildDrawList(frame, renderer);
            return frame.underlayPunchoutRect;
        }
        return draw();
    };
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "text-drag") {
        const auto page = dir / "selection.html";
        std::ofstream(page) << R"HTML(<!doctype html><title>Selection</title>
            <body style="margin:60px;font:26px/30px system-ui"><p>Selected words</p>
            <textarea style="width:500px;height:96px" oninput="document.title='Dropped '+this.value"></textarea>
            <script>
              addEventListener("dragstart", e => {
                e.preventDefault(); // Stop before AppKit starts tracking the system pointer.
                document.title = "Drag " + e.dataTransfer.getData("text/plain");
              });
            </script>)HTML";
        app.navigateActiveTab("file://" + page.string());
        if (!until("Selection")) return fail("Missing selection fixture");
        app.onInput(InputEvent::signal(InputEvent::FocusGained));
        auto mouse = [&](InputEvent::Type type, int x, int y) {
            auto event = InputEvent::signal(type);
            event.x = x;
            event.y = y + Metrics::kToolbarHeight;
            event.clickCount = 1;
            app.onInput(event);
            draw();
        };
        mouse(InputEvent::MouseMove, 60, 75);
        mouse(InputEvent::MouseDown, 60, 75);
        mouse(InputEvent::MouseMove, 130, 75);
        mouse(InputEvent::MouseMove, 266, 75);
        mouse(InputEvent::MouseUp, 266, 75);
        app.executeActiveTabJs("document.title = getSelection().toString().trim()");
        if (!until("Selected words")) return fail("Pointer selection failed");
        for (int i = 0; i < 15; ++i) draw();
        mouse(InputEvent::MouseDown, 95, 75);
        mouse(InputEvent::MouseMove, 97, 75);
        mouse(InputEvent::MouseMove, 120, 145);
        const bool dragged = until("Drag Selected words", 100);
        mouse(InputEvent::MouseUp, 120, 145);
        if (!dragged) return fail("Immediate motion replaced the selection instead of starting a drag");
        DragData fragment;
        fragment.isFragment = true;
        fragment.text = title().substr(5);
        const auto& tab = app.activeWebSlotForTesting().tab;
        if (!dropTextInMacWebView(tab->nativeChildViewHandle(), fragment.text, 120, 145 + tab->nativeTopContentInset()) ||
            !until("Dropped Selected words", 100)) return fail("Native drop did not insert the selected text");
        const auto& bar = app.toolbar();
        const auto address = bar.tabRect(bar.selected).center();
        DragEvent drop{};
        drop.x = address.x;
        drop.y = address.y;
        if (!app.onDragEntered(drop, fragment) || !app.onDragPerformed(drop, fragment) ||
            !bar.editing() || bar.addressEditorText() != fragment.text)
            return fail("The active page's selection did not reach the address editor");
        return 0;
    }
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "toolbar-drag")
        return exerciseMacToolbarDrag(app, renderer, dir.string());
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "inline")
        return exerciseInlineMenu(app, dir, draw, until);
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "passkeys")
        return exercisePasskeyScripts(app, dir, draw, until);
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "refresh-navigation")
        return exerciseRefreshNavigation(app, dir, drawFrame);
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "refresh-fade")
        return exerciseRefreshFade(app, renderer, dir, drawFrame);
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "feedback")
        return exercisePageFeedback(app, dir, drawFrame);
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "motion") {
        if (int result = exerciseNativePageMotion(app, renderer, dir, draw)) return result;
        if (!checkMacWheelDistances()) return fail("Mouse lost line travel or faster system acceleration");
        return 0;
    }
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "previews") {
        const char* shots = std::getenv("SAFARIUM_PREVIEW_SHOTS");
        if (!renderTabPreviews(app, renderer, shots ? fs::path(shots) : dir))
            return fail("Composited preview did not preserve the thumbnail, live footer or wrapped title");
        renderer.resize(2400, 1600, 2);
        const auto file = dir / "preview.html";
        std::ofstream(file) << "<title>Live preview</title><body style='background:#222;height:300vh'>";
        auto& bar = app.toolbar();
        bar.newTab();
        app.navigateActiveTab("file://" + file.string());
        if (!until("Live preview")) return fail("Preview page did not load");
        app.onInput(InputEvent::signal(InputEvent::FocusGained));
        auto hover = [&](Vec2 point) {
            auto move = InputEvent::signal(InputEvent::MouseMove);
            move.x = point.x; move.y = point.y;
            app.onInput(move);
            for (int i = 0; i < 75; ++i) draw();
        };
        const auto window = app.nativeWindowHandleForTesting();
        const auto anchor = bar.tabRect(bar.selected);
        hover(anchor.center());
        lg::Rect box{};
        const auto page = draw();
        bool darkPreview = false;
        const auto view = visibleMacPreviewForTesting(window, box, &darkPreview);
        if (!darkPreview) {
            const auto& slot = app.activeWebSlotForTesting();
            std::cerr << "Address preview visible=" << bool(view) << " active=" << bar.addressPreviewVisible()
                      << " pageDark=" << slot.darkPage << " canvas=" << slot.pageBackground.x
                      << " anchor=" << anchor.x << " current=" << bar.tabRect(bar.selected).x << '\n';
            return fail("Native address preview ignored the dark toolbar");
        }
        if (!view || !bar.addressPreviewVisible() || box.w != 280 || box.h != 56 ||
            std::abs(box.center().x - anchor.center().x) > 1 || box.y != std::max(anchor.bottom() + 6.f, page.y))
            return fail("Missing or displaced native address preview");
        // Switching to a light page and back to a dark page must toggle the dedicated material cleanly.
        const auto lightFile = dir / "preview_light.html";
        std::ofstream(lightFile) << "<title>Light preview</title><body style='margin:0;background:#fff;height:300vh'>";
        app.navigateActiveTab("file://" + lightFile.string());
        if (!until("Light preview")) return fail("Light preview page did not load");
        hover({10, 400});
        hover(bar.tabRect(bar.selected).center());
        lg::Rect lightBox{};
        bool lightIsDark = true;
        if (visibleMacPreviewForTesting(window, lightBox, &lightIsDark) != view || lightIsDark)
            return fail("Native address preview stayed dark on a light page");
        app.navigateActiveTab("file://" + file.string());
        if (!until("Live preview")) return fail("Dark preview page did not reload");
        hover({10, 400});
        hover(bar.tabRect(bar.selected).center());
        bool darkAgain = false;
        if (visibleMacPreviewForTesting(window, box, &darkAgain) != view || !darkAgain)
            return fail("Native address preview failed to switch back to dark glass");
        hover(bar.tabRect(0).center());
        if (visibleMacPreviewForTesting(window, box) != view || bar.previewTab() != 0 ||
            box.w != 276 || box.h != 224) return fail("Native preview was not reused for the inactive tab");
        app.onInput(InputEvent::signal(InputEvent::FocusLost));
        draw();
        if (visibleMacPreviewForTesting(window, box)) return fail("Preview survived focus loss");

        // R3: Tab Overview pinch-back renders full viewport resolution instead of 560px thumbnails or 640px screencasts.
        app.onInput(InputEvent::signal(InputEvent::FocusGained));
        while (bar.tabs.size() > 1) app.closeTab(int(bar.tabs.size()) - 1);
        app.selectTab(0);

        const auto ovA = dir / "ov_a.html";
        const auto ovB = dir / "ov_b.html";
        const auto ovC = dir / "ov_c.html";
        std::ofstream(ovA) << "<!doctype html><title>OV A</title><body style='margin:0;height:200vh;background:linear-gradient(135deg,#1155ff,#092466)'><h1 style='color:#fff;padding:64px'>OV A</h1>";
        std::ofstream(ovB) << "<!doctype html><title>OV B</title><body style='margin:0;height:200vh;background:linear-gradient(135deg,#ff5511,#661f06)'><h1 style='color:#fff;padding:64px'>OV B</h1>";
        std::ofstream(ovC) << "<!doctype html><title>OV C</title><body style='margin:0;height:200vh;background:linear-gradient(135deg,#22aa44,#0a4419)'><h1 style='color:#fff;padding:64px'>OV C</h1>";

        auto waitFullLive = [&](const char* expectedTitle) {
            for (int i = 0; i < 300; ++i) {
                draw();
                const auto& s = app.activeWebSlotForTesting();
                if (!app.isActiveWebLoading() && title() == expectedTitle && s.entryId > 0 &&
                    s.frame && s.frame.width() >= 2400 && isMeaningfulThumbnailFrame(s.frame)) {
                    return true;
                }
            }
            return false;
        };

        app.navigateActiveTab("file://" + ovA.string());
        if (!waitFullLive("OV A")) return fail("fixture OV A did not paint full-res frame");
        bar.newTab();
        app.navigateActiveTab("file://" + ovB.string());
        if (!waitFullLive("OV B") || !app.hasTabThumbnail(0))
            return fail("fixture OV B did not paint or capture OV A thumbnail");

        struct CardImageInfo { lg::Rect frame; int width = 0; };
        auto collectMainCards = [&](const DrawList& dl) {
            std::vector<CardImageInfo> cards;
            for (const auto& img : dl.images) {
                if (img.style.layer != ImageLayer::Main || !img.image) continue;
                auto it = std::find_if(cards.begin(), cards.end(), [&](const CardImageInfo& c) {
                    return std::abs(c.frame.x - img.frame.x) < 1.f && std::abs(c.frame.y - img.frame.y) < 1.f;
                });
                if (it == cards.end()) cards.push_back({img.frame, img.image.width()});
            }
            std::sort(cards.begin(), cards.end(), [](const CardImageInfo& a, const CardImageInfo& b) {
                return a.frame.x < b.frame.x;
            });
            return cards;
        };
        auto pinchAt = [&](Vec2 pt, ScrollPhase phase, float delta) {
            auto ev = InputEvent::signal(InputEvent::Magnify);
            ev.x = pt.x; ev.y = pt.y; ev.precise = true; ev.phase = phase; ev.magnification = delta;
            app.onInput(ev);
        };
        // Every card scales by the same amount. The expanding destination
        // is drawn last, even when only a sliver of a neighbor remains.
        auto destinationPixels = [](const DrawList& frame) {
            for (auto it = frame.images.rbegin(); it != frame.images.rend(); ++it)
                if (it->style.layer == ImageLayer::Main && it->image && it->frame.w > 150)
                    return it->image.width();
            return 0;
        };
        auto verifyPinchReleaseToFullRes = [&](Vec2 pt, int targetTab, const char* expectedTitle) {
            pinchAt(pt, ScrollPhase::Changed, 0.18f);
            pinchAt(pt, ScrollPhase::Changed, 0.18f);
            pinchAt(pt, ScrollPhase::Ended, 0.f);
            bool sawCover = false, settled = false;
            for (int i = 0; i < 160; ++i) {
                const DrawList f = drawFrame();
                if (bar.overviewActive) {
                    if (destinationPixels(f) < 2400)
                        return fail("Overview release spring dropped below full resolution");
                } else if (f.underlayPunchoutRect.w == 0) {
                    const bool fullCover = std::any_of(f.images.begin(), f.images.end(), [](const auto& img) {
                        return img.style.layer == ImageLayer::Backdrop && img.frame.w >= 1199 &&
                               img.image && img.image.width() >= 2400;
                    });
                    if (!fullCover) return fail("overviewExitCoverFrames handoff used low-res thumbnail");
                    sawCover = true;
                } else if (f.underlayPunchoutRect.w == 1200 && !app.isTabOverviewOpen()) {
                    settled = true;
                    break;
                }
            }
            if (!sawCover || !settled || bar.selected != targetTab || title() != expectedTitle)
                return fail("pinch-back did not complete full-res cover handoff to live tab");
            return 0;
        };

        // Case 1: Released background slot.frame uses full-res tabPreviews_ during pinch, release, and exit cover,
        // while non-zoomed background grid cards remain at 560px.
        app.setTabOverviewOpen(true, true);
        DrawList ov1;
        for (int i = 0; i < 5; ++i) ov1 = drawFrame();
        auto gridCards1 = collectMainCards(ov1);
        if (gridCards1.size() != 2 || gridCards1[0].width != 560 || gridCards1[1].width < 2400)
            return fail("resting Tab Overview grid cards mismatch (expected 560px bg / full-res active)");
        const Vec2 card0Pt = gridCards1[0].frame.center();
        pinchAt(card0Pt, ScrollPhase::Began, 0.f);
        pinchAt(card0Pt, ScrollPhase::Changed, 0.16f);
        pinchAt(card0Pt, ScrollPhase::Changed, 0.16f);
        const DrawList interactive1 = drawFrame();
        auto pinchCards1 = collectMainCards(interactive1);
        if (pinchCards1.size() != 2 || pinchCards1[0].frame.w <= gridCards1[0].frame.w ||
            pinchCards1[0].width < 2400)
            return fail("interactive pinch-back did not use full-res on zoom card");
        if (verifyPinchReleaseToFullRes(card0Pt, 0, "OV A") != 0) return 1;

        // Case 2: Active tab temporarily holding a 640x400 screencast frame rejects it in favor of full-res preview.
        if (!waitFullLive("OV A")) return fail("OV A lost full-res live frame before screencast test");
        app.setDownloadsPopoverOpen(true, true);
        app.executeActiveTabJs("document.body.style.borderTop='1px solid #1155fe'");
        bool sawLowResSlot = false;
        for (int i = 0; i < 90; ++i) {
            drawFrame();
            const int w = app.activeWebSlotForTesting().frame.width();
            if (w > 0 && w <= 700) { sawLowResSlot = true; break; }
        }
        if (!sawLowResSlot) return fail("screencast did not populate low-res slot.frame");
        app.setTabOverviewOpen(true, true);
        DrawList ov2 = drawFrame();
        auto gridCards2 = collectMainCards(ov2);
        if (gridCards2.size() != 2 || gridCards2[1].width != 560)
            return fail("missing overview cards or background card 1 not 560px for screencast test");
        const Vec2 card0Pt2 = gridCards2[0].frame.center();
        pinchAt(card0Pt2, ScrollPhase::Began, 0.f);
        pinchAt(card0Pt2, ScrollPhase::Changed, 0.18f);
        const DrawList interactive2 = drawFrame();
        auto pinchCards2 = collectMainCards(interactive2);
        if (pinchCards2.size() != 2 || pinchCards2[0].width < 2400 || pinchCards2[1].width != 560)
            return fail("pinch-back used 640px screencast frame instead of full-res preview");
        if (verifyPinchReleaseToFullRes(card0Pt2, 0, "OV A") != 0) return 1;

        // Case 3: Never-visited background tab (only 560px thumbnail, no tabPreviews_) upgrades via high-quality snapshot.
        app.openBackgroundTab("file://" + ovC.string());
        bool bgReady = false;
        for (int i = 0; i < 400; ++i) {
            drawFrame();
            if (bar.tabs.size() == 3 && bar.tabs[1].title == "OV C" && app.hasTabThumbnail(1)) {
                bgReady = true;
                break;
            }
        }
        if (!bgReady || bar.selected != 0) {
            std::cerr << "Case3 bgReady=" << bgReady
                      << " tabs=" << bar.tabs.size()
                      << " title1=" << (bar.tabs.size() >= 3 ? bar.tabs[1].title : std::string{})
                      << " hasThumb1=" << (bar.tabs.size() >= 3 ? app.hasTabThumbnail(1) : false)
                      << " selected=" << bar.selected << '\n';
            return fail("never-visited background tab C did not prepare thumbnail");
        }
        for (int i = 0; i < 10; ++i) drawFrame();
        app.setTabOverviewOpen(true, true);
        DrawList ov3;
        for (int i = 0; i < 5; ++i) ov3 = drawFrame();
        auto gridCards3 = collectMainCards(ov3);
        if (gridCards3.size() != 3 || gridCards3[1].width != 560 || gridCards3[2].width != 560)
            return fail("never-visited background tab did not start with 560px grid thumbnail");
        const Vec2 newCardPt = gridCards3[1].frame.center();
        pinchAt(newCardPt, ScrollPhase::Began, 0.f);
        pinchAt(newCardPt, ScrollPhase::Changed, 0.18f);
        bool upgradedToFullRes = false;
        for (int i = 0; i < 90; ++i) {
            const DrawList pf = drawFrame();
            auto cards = collectMainCards(pf);
            if (destinationPixels(pf) >= 2400) {
                upgradedToFullRes = true;
                // Background non-zoomed sibling card (card 2) must stay at 560px.
                if (cards.size() >= 3 && cards[2].width != 560)
                    return fail("non-zoomed background sibling card did not stay at 560px thumbnail");
                break;
            }
        }
        if (!upgradedToFullRes)
            return fail("pinch-back on never-visited background tab did not upgrade via high-res snapshot");
        if (verifyPinchReleaseToFullRes(newCardPt, 1, "OV C") != 0) return 1;
        // Re-enter the grid while the native child is still warm behind a
        // navigation cover. The translucent grid must not reveal the page.
        if (!waitFullLive("OV C")) return fail("Missing live tab before overview re-entry");
        bar.onAction(BrowserToolbar::Action::Reload, bar.selected);
        DrawList covered;
        app.buildDrawList(covered, renderer);
        if (!app.activeWebSlotForTesting().reloadHold || !macUnderlayMatchesPageForTesting(window))
            return fail("Could not stage a covered native page");
        pinchAt(newCardPt, ScrollPhase::Began, 0);
        pinchAt(newCardPt, ScrollPhase::Changed, -.02f);
        pinchAt(newCardPt, ScrollPhase::Changed, -.85f);
        for (int i = 0; i < 4; ++i) app.buildDrawList(covered, renderer);
        if (!app.isTabOverviewOpen() || covered.underlayPunchoutRect.w || macUnderlayMatchesPageForTesting(window))
            return fail("A full-size native page was visible behind the overview grid");
        pinchAt(newCardPt, ScrollPhase::Ended, 0);
        return 0;
    }
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "lightbox") {
        const auto file = dir / "lightbox.html";
        std::ofstream(file) << R"HTML(<!doctype html><title>Loading</title>
            <style>body{margin:0}main{height:4000px}aside{position:fixed;inset:0;background:#111}</style>
            <main>Feed</main><aside role="dialog" aria-modal="true"></aside>
            <script>
            const root = document.querySelector('aside').attachShadow({mode:'open'});
            const img = document.createElement('img');
            img.style.cssText='width:100%;height:100%;object-fit:contain';
            img.onload = () => document.title = 'Lightbox';
            img.src = 'data:image/svg+xml,' + encodeURIComponent('<svg xmlns="http://www.w3.org/2000/svg" width="1600" height="1000"><rect width="100%" height="100%" fill="orange"/></svg>');
            root.append(img);
            let wheels = 0;
            // A busy, non-cancelling page handler must not serialize native zoom.
            addEventListener('wheel', e => {
                if (!e.ctrlKey) return;
                ++wheels;
                const deadline = performance.now() + 60;
                while (performance.now() < deadline) {}
            }, {passive:false});
            </script>)HTML";
        app.navigateActiveTab("file://" + file.string());
        if (!until("Lightbox")) return fail("Image dialog did not load");
        const auto& slot = app.activeWebSlotForTesting();
        slot.tab->probeScrollState(630, 590);
        for (int i = 0; i < 100 && !(slot.viewport.viewportOverlay && slot.viewport.pinchOnImage); ++i) draw();
        if (!slot.viewport.viewportOverlay || !slot.viewport.pinchOnImage) return fail("Image dialog not detected");
        gesture(InputEvent::Magnify, ScrollPhase::Began, 0);
        int advances = 0;
        for (int i = 0; i < 24; ++i) {
            const float before = slot.viewportScale;
            gesture(InputEvent::Magnify, ScrollPhase::Changed, .03f);
            if (slot.viewportScale > before) ++advances;
        }
        for (int i = 0; i < 60 && slot.viewportScale < 2.f; ++i) draw();
        std::cout << "Lightbox scale=" << slot.viewportScale << " advancing samples=" << advances << "/24\n";
        if (std::abs(slot.viewportScale - std::pow(1.03f, 24)) > .03f)
            return fail("Image zoom lost magnification");
        for (int i = 0; i < 16; ++i) gesture(InputEvent::Magnify, ScrollPhase::Changed, -.06f);
        if (draw().w >= 1199) return fail("Image zoom stalled at the elastic boundary");
        for (int i = 0; i < 16; ++i) gesture(InputEvent::Magnify, ScrollPhase::Changed, .06f);
        gesture(InputEvent::Magnify, ScrollPhase::Ended, 0);
        for (int i = 0; i < 60 && slot.viewportScale < 1.5f; ++i) draw();
        if (draw().w != 1200 || slot.viewportScale < 1.5f) return fail("Image zoom did not resume after reversal");
        gesture(InputEvent::Magnify, ScrollPhase::Began, -.5f);
        gesture(InputEvent::Magnify, ScrollPhase::Changed, -.20f);
        gesture(InputEvent::Magnify, ScrollPhase::Ended, 0);
        for (int i = 0; i < 100; ++i) {
            if (draw().w == 1200 && slot.viewportScale == 1 && !slot.viewport.pinching) break;
        }
        if (draw().w != 1200 || slot.viewportScale != 1) return fail("Image pinch did not settle at 1x");
        app.executeActiveTabJs("document.title = 'wheels ' + wheels");
        if (!until("wheels 0", 100)) return fail("Image zoom waited for page wheel events");
        // A custom zoom surface in the same dialog must still get its wheels.
        app.executeActiveTabJs(R"JS(
            const canvas = document.createElement('canvas');
            canvas.style.cssText='width:100%;height:100%';
            img.replaceWith(canvas);
            canvas.addEventListener('wheel', e => {
                if (e.ctrlKey) { e.preventDefault(); document.title = 'handled'; }
            }, {passive:false});
            document.title = 'canvas';
        )JS");
        if (!until("canvas")) return fail("Canvas did not replace the image");
        slot.tab->probeScrollState(630, 590);
        for (int i = 0; i < 100 && !slot.viewport.consumesPinch; ++i) draw();
        if (!slot.viewport.consumesPinch || slot.viewport.pinchOnImage) return fail("Stale image hit test");
        gesture(InputEvent::Magnify, ScrollPhase::Began, 0);
        gesture(InputEvent::Magnify, ScrollPhase::Changed, .12f);
        gesture(InputEvent::Magnify, ScrollPhase::Ended, 0);
        if (!until("handled", 100)) return fail("Canvas lost page-owned pinch handling");
        return 0;
    }
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "video") {
        const auto file = dir / "video-scroll.html";
        std::ofstream video(file);
        video << R"HTML(<!doctype html><title>preparing</title>
            <style>body{margin:0;height:14000px;background:repeating-linear-gradient(#fff,#dfd 120px)}
            video{position:sticky;top:0;width:100%;height:52vh;object-fit:cover;display:block}</style>
            <video id="player" muted loop autoplay playsinline></video><main></main>
            <script>
            document.querySelector('main').innerHTML='<p>Scroll while playing</p>'.repeat(300);
            let frames=0,previous=0,gap=0,errors=0,events=0,scrollGap=0,lastScroll=0;
            player.addEventListener('error',()=>errors++);
            player.addEventListener('pause',()=>errors++);
            addEventListener('scroll',()=>{
                const t=performance.now();
                if(lastScroll)scrollGap=Math.max(scrollGap,t-lastScroll);
                lastScroll=t;events++;
            });
            function frame(t){
                if(previous)gap=Math.max(gap,t-previous);
                if(++frames===15)document.title='playing';
                previous=t;player.requestVideoFrameCallback(frame);
            }
            player.requestVideoFrameCallback(frame);
        )HTML";
        if (const auto* source = std::getenv("SAFARIUM_TEST_VIDEO")) {
            const auto path = dir / "sample.mp4";
            fs::create_symlink(fs::absolute(source), path);
            video << "player.src='sample.mp4';";
        } else {
            video << R"JS(
                const c=document.createElement('canvas'),ctx=c.getContext('2d');
                c.width=1280;c.height=720;
                setInterval(()=>{
                    ctx.fillStyle='#204b91';ctx.fillRect(0,0,c.width,c.height);
                    ctx.fillStyle='white';ctx.fillRect((performance.now()/3)%1200,100,80,500);
                },16);
                player.srcObject=c.captureStream(60);
            )JS";
        }
        video << "</script>";
        video.close();
        const auto opener = dir / "return-to-video.html";
        std::ofstream(opener) << "<!doctype html><title>other tab</title><p>Another page</p>";
        app.navigateActiveTab("file://" + opener.string());
        if (!until("other tab")) return fail("Opener did not load");
        app.openBackgroundTab("file://" + file.string());
        const auto hiddenUntil = std::chrono::steady_clock::now() + 4200ms;
        while (std::chrono::steady_clock::now() < hiddenUntil) draw();
        if (app.toolbar().tabs.size() != 2 || app.toolbar().tabs[1].title != "preparing")
            return fail("Background video did not load in its deferred state");
        app.selectTab(1);
        if (!until("playing")) return fail("Video did not start after background activation");
        app.selectTab(0);
        if (!until("other tab")) return fail("Could not return to opener");
        const auto returnAt = std::chrono::steady_clock::now() + 4200ms;
        while (std::chrono::steady_clock::now() < returnAt) draw();
        app.selectTab(1);
        if (!until("playing")) return fail("Video tab was lost while hidden");
        app.executeActiveTabJs("document.title = 'resumed'");
        if (!until("resumed")) return fail("Page script stopped responding after tab switch");
        app.executeActiveTabJs("document.title = 'playing'");
        if (!until("playing")) return fail("Video tab stopped responding");
        app.executeActiveTabJs("scrollTo(0,1200)");
        for(int i=0;i<30;++i)draw();
        app.executeActiveTabJs("previous=lastScroll=frames=gap=events=scrollGap=errors=0");
        int captures=0;
        double peak=0;
        const auto& tab=app.activeWebSlotForTesting();
        for(int cycle=0;cycle<8;++cycle){
            const float start=tab.viewport.y;
            const float dy=cycle%2 ? 32.f : -32.f;
            for(int i=0;i<90;++i){
                auto before=std::chrono::steady_clock::now();
                const auto revision=tab.frame.revision();
                auto rect=gesture(InputEvent::Scroll,i?ScrollPhase::Changed:ScrollPhase::Began,0,dy);
                if(!i)rect=draw();
                if(rect.w!=1200 || tab.failure.error())return fail("Video lost its live surface during scroll");
                if(tab.frame.revision()!=revision)++captures;
                peak=std::max(peak,std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-before).count());
            }
            gesture(InputEvent::Scroll,ScrollPhase::Ended,0);
            for(int i=0;i<4;++i)draw();
            std::cerr << "Video scroll " << cycle << " y=" << tab.viewport.y << " video=" << tab.hasPlayableVideo << '\n';
            if((tab.viewport.y-start)*(dy>0?-1:1)<2000)return fail("Video scroll stopped or failed to reverse");
        }
        app.executeActiveTabJs(R"JS(
            const ok=frames>250 && events>200 && !errors && !player.paused && !player.error && gap<350 && scrollGap<400;
            document.title=(ok?'pass ':'fail ')+[frames,events,errors,Math.round(gap),Math.round(scrollGap)].join(' ');
        )JS");
        for(int i=0;i<50 && title()=="playing";++i)draw();
        std::cerr<<"Video frames, scroll events, errors, frame and scroll gaps (ms) " << title()
                 << " peak tick ms " << peak << " capture revisions " << captures << '\n';
        if (!title().starts_with("pass ")) return fail("Video playback or scrolling stalled");
        if (captures > 8) return fail("Repeated full-page readbacks while scrolling video");
        const auto lastCapture = tab.frame.revision();
        for (int i = 0; i < 90 && tab.frame.revision() == lastCapture; ++i) draw();
        if (tab.frame.revision() == lastCapture || tab.frame.width() != 2400)
            return fail("Video scroll did not refresh the full-size history frame after settling");
        return 0;
    }
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "tab-colors") {
        if (!safariumVerifyExtensionPullToRefreshGuardForTesting())
            return fail("CEF attached a duplicate spinner to a page or extension popup");
        renderer.resize(2400, 1600, 2);
        for (bool dark : {false, true}) {
            const char* name = dark ? "Dark" : "Light";
            const auto page = dir / (std::string(name) + ".html");
            std::ofstream(page) << "<!doctype html><title>" << name << "</title>"
                "<style>html,body{margin:0;height:3000px;background:" << (dark ? "#191919" : "white") <<
                "}header{position:fixed;inset:0 0 auto;height:52px;background:"
                << (dark ? "#292929" : "white") << "}</style><header></header>";
            if (dark) app.toolbar().newTab();
            app.navigateActiveTab("file://" + page.string());
            if (!until(name)) return fail("Cannot load contrasting tab");
            for (int i = 0; i < 120; ++i) {
                draw();
                const auto& slot = app.activeWebSlotForTesting();
                if (slot.frame && slot.pageBackground.w > 0 && (slot.pageBackground.x < .5f) == dark &&
                    slot.darkPage == dark) break;
                if (i == 119) return fail("Page colors did not settle");
            }
        }
        for (int i = 0; i < 30; ++i) draw();
        for (int index : {0, 1}) {
            app.selectTab(index);
            // Capture synchronously, before the selected child can send another image.
            DrawList first;
            app.buildDrawList(first, renderer);
            if (!first.toolbarReflections.empty()) return fail("Unexpected toolbar lens on tab change");
            if (first.underlayPunchoutRect.w != 1200 ||
                !macUnderlayMatchesPageForTesting(app.nativeWindowHandleForTesting()))
                return fail("Warm tab exposed the previous page's background");
            const auto tint = nativeTint();
            if (!liveInset(first) || tint.alpha == 0) return fail("Missing native first toolbar frame");
            const int mean = int(tint.r * 255);
            if ((index == 0 && mean < 175) || (index == 1 && mean > 100))
                return fail("First toolbar frame retained the previous tab's tint");
            for (int i = 0; i < 30; ++i) draw();
        }
        // The post-pinch snapshot covers the last transform. A later paint
        // with no resize, scroll or navigation must still refresh the toolbar.
        auto headingMatches = [&](bool light) {
            for (int i = 0; i < 180; ++i) {
                draw();
                float mean = 0, high = 0, low = 0;
                if (app.sampleActiveWebHeadingContrast(mean, high, low) &&
                    (light ? mean > 200 : mean < 80)) return true;
            }
            return false;
        };
        if (!headingMatches(false)) return fail("Missing dark tab heading before pinch");
        for (auto phase : {ScrollPhase::Ended, ScrollPhase::Cancelled}) {
            const auto& slot = app.activeWebSlotForTesting();
            const float before = slot.viewportScale;
            gesture(InputEvent::Magnify, ScrollPhase::Began, 0);
            for (int i = 0; i < 6; ++i) gesture(InputEvent::Magnify, ScrollPhase::Changed, .04f);
            for (int i = 0; i < 90 && slot.viewportScale <= before + .1f; ++i) draw();
            if (slot.viewportScale <= before + .1f) return fail("No live zoom before release");
            app.executeActiveTabJs("for (const el of document.querySelectorAll('html,body,header')) el.style.background='white'");
            gesture(InputEvent::Magnify, phase, 0);
            if (!headingMatches(true)) return fail("Pinch release did not refresh the tab heading");
            app.executeActiveTabJs("for (const el of document.querySelectorAll('html,body,header')) el.style.background='#191919'");
            if (!headingMatches(false)) return fail("Paint observation did not resume after pinch");
        }

        // Content zoom can change the page theme through responsive layout.
        // Trackpad magnification moves the underlying pixels within that theme.
        {
            auto sampleTopMean = [&](int& outMean) {
                if (!liveInset(drawFrame())) return false;
                const auto tint = nativeTint();
                outMean = int(tint.r * 255);
                return tint.alpha > 0;
            };
            auto waitToolbarPolarity = [&](bool expectDark, const char* tag) {
                for (int i = 0; i < 150; ++i) {
                    drawFrame();
                    if (app.activeWebSlotForTesting().darkPage != expectDark) continue;
                    int mean = 0;
                    if (sampleTopMean(mean) && (expectDark ? (mean < 110) : (mean > 170))) {
                        return true;
                    }
                }
                int mean = -1;
                sampleTopMean(mean);
                std::cerr << "native polarity mismatch tag=" << tag
                          << " expectDark=" << expectDark
                          << " actualDark=" << app.activeWebSlotForTesting().darkPage
                          << " mean=" << mean << '\n';
                return false;
            };

            const auto article = dir / "toolbar_article.html";
            std::ofstream(article) << R"HTML(<!doctype html><title>ToolbarArticle</title>
<style>
body{margin:0;height:3000px;background:white}
.hero,nav{height:120px;background:#191919}
nav{position:sticky;top:0;margin-top:600px}
</style><div class="hero"></div><nav></nav>)HTML";
            app.navigateActiveTab("file://" + article.string());
            // Match Safari 27.3: static non-fixed top banners never tint the toolbar;
            // the toolbar matches the white body canvas until the sticky nav docks.
            if (!until("ToolbarArticle") || !waitToolbarPolarity(false, "article-origin.png"))
                return fail("Static dark masthead unexpectedly tinted the white-body toolbar");
            app.executeActiveTabJs("scrollTo(0,360)");
            if (!waitToolbarPolarity(false, "article-body.png"))
                return fail("Toolbar kept dark controls over a white article");
            app.executeActiveTabJs("scrollTo(0,960)");
            if (!waitToolbarPolarity(true, "article-nav.png"))
                return fail("Toolbar kept light controls over a pinned dark navigation bar");
            if (nativeTint().blurred || nativeTint().alpha < .99f)
                return fail("A distinct pinned masthead exposed the scrolling canvas");
            // On a scripted reversal, WebKit keeps the previous dark fill
            // until the owning navigation loses its layout box.
            app.executeActiveTabJs("scrollTo(0,360)");
            for (int i = 0; i < 90 && std::abs(app.activeWebSlotForTesting().viewport.y - 360) > 1; ++i)
                draw();
            if (std::abs(app.activeWebSlotForTesting().viewport.y - 360) > 1 ||
                !waitToolbarPolarity(true, "article-unpinned.png") || nativeTint().blurred)
                return fail("A scripted reversal discarded the navigation color");
            app.executeActiveTabJs("document.querySelector('nav').remove()");
            if (!waitToolbarPolarity(false, "article-removed.png") || !nativeTint().blurred)
                return fail("Removing the navigation did not expose the white article");
            app.executeActiveTabJs("scrollTo(0,0)");
            if (!waitToolbarPolarity(false, "article-return.png"))
                return fail("Toolbar did not stay on white body canvas over static masthead at origin");

            // Safari 27.3 live DOM tinting & ink polarity matrix:
            // - Accent-colliding #0077f0 fixed bar (ipsw.me) falls back to white body with black ink.
            // - Non-colliding #0066cc and #00a854 fixed bars tint with white ink (sRGB luma <= 0.50).
            // - Light chromatic #f57c00 fixed bar tints with black ink (sRGB luma > 0.50).
            // - backdrop-filter on a fixed bar suppresses tinting and keeps body canvas.
            // - Horizontal gradient suppresses tinting; vertical gradient tints to top stop.
            struct SafariTintCase {
                const char* tag;
                const char* navCss;
                bool expectDark;
                int minR, maxR, minB, maxB;
            };
            constexpr SafariTintCase safariCases[] = {
                {"ipsw-blue",   "background:#0077f0",                                    false, 240, 255, 240, 255},
                {"med-blue",    "background:#0066cc",                                    true,    0,  20, 180, 220},
                {"green-bar",   "background:#00a854",                                    true,    0,  20,  65, 105},
                {"orange-bar",  "background:#f57c00",                                    false, 220, 255,   0,  25},
                {"backdrop-bf", "background:rgba(18,52,86,.9);backdrop-filter:blur(24px)", false, 240, 255, 240, 255},
                {"v-gradient",  "background:linear-gradient(180deg,#123456,#0a1f33)",    true,   10,  35,  70, 105},
                {"h-gradient",  "background:linear-gradient(90deg,#0066cc,#e02424)",     false, 240, 255, 240, 255},
            };
            const auto safariPage = dir / "safari_tint_cases.html";
            std::ofstream(safariPage) << R"HTML(<!doctype html><title>SafariTint</title>
<style>body{margin:0;height:2000px;background:#fff}nav{position:fixed;inset:0 0 auto;height:56px}</style><nav></nav>)HTML";
            app.navigateActiveTab("file://" + safariPage.string());
            if (!until("SafariTint")) return fail("SafariTint page did not load");
            for (const auto& tc : safariCases) {
                app.executeActiveTabJs(std::string("(()=>{const n=document.querySelector('nav');const next=n.cloneNode(false);next.style.cssText='") +
                                       tc.navCss + "';n.replaceWith(next);})()");
                bool matched = false;
                for (int i = 0; i < 120; ++i) {
                    drawFrame();
                    const auto tint = nativeTint();
                    const int r = int(std::lround(tint.r * 255.f));
                    const int b = int(std::lround(tint.b * 255.f));
                    if (app.activeWebSlotForTesting().darkPage == tc.expectDark &&
                        r >= tc.minR && r <= tc.maxR && b >= tc.minB && b <= tc.maxB) {
                        matched = true;
                        break;
                    }
                }
                if (!matched) {
                    const auto tint = nativeTint();
                    std::cerr << "SafariTint mismatch tag=" << tc.tag
                              << " dark=" << app.activeWebSlotForTesting().darkPage
                              << " expectDark=" << tc.expectDark
                              << " rgb=(" << int(tint.r * 255) << "," << int(tint.g * 255) << "," << int(tint.b * 255) << ")\n";
                    return fail("Live Safari toolbar tint rule failed");
                }
            }

            const auto respPage = dir / "r4_native_responsive.html";
            std::ofstream(respPage) << R"HTML(<!doctype html><title>ZoomRespNative</title>
<style>
*{margin:0;padding:0}
html,body{background:#ffffff;height:3000px}
header{position:fixed;inset:0 0 auto;height:56px;background:#ffffff}
@media (max-width:950px){html,body,header{background:#111827}}
@media (min-width:1400px){html,body,header{background:#18181b}}
</style><header></header>)HTML";
            app.navigateActiveTab("file://" + respPage.string());
            if (!until("ZoomRespNative")) return fail("native responsive page did not load");

            auto sendCmdKey = [&](char ch) {
                InputEvent ev = InputEvent::signal(InputEvent::KeyDown);
                ev.cmd = true;
                ev.ch = ch;
                app.onInput(ev);
            };
            app.applyZoomToActiveTab(100);
            if (!waitToolbarPolarity(false, "r4_100_a.png"))
                return fail("native 100% zoom did not show light toolbar");
            app.applyZoomToActiveTab(150);
            if (app.zoomPercent() != 150 || !waitToolbarPolarity(true, "r4_150.png"))
                return fail("native 150% zoom-in did not update toolbar to dark");
            sendCmdKey('='); // 175%
            sendCmdKey('='); // 200%
            if (app.zoomPercent() != 200 || !waitToolbarPolarity(true, "r4_200.png"))
                return fail("native 200% Cmd+ zoom-in did not keep toolbar dark");
            app.applyZoomToActiveTab(100);
            if (!waitToolbarPolarity(false, "r4_100_b.png"))
                return fail("native 100% zoom-out did not restore light toolbar");
            sendCmdKey('-'); // 85%
            sendCmdKey('-'); // 75%
            if (app.zoomPercent() != 75 || !waitToolbarPolarity(true, "r4_75.png"))
                return fail("native 75% Cmd- zoom-out did not update toolbar to dark");
            app.applyZoomToActiveTab(100);
            if (!waitToolbarPolarity(false, "r4_100_c.png"))
                return fail("native zoom reset did not restore light toolbar");

            // restoreZoomForActiveTab updates chrome color when per-site/default zoom changes.
            app.settingsStore().data().defaultPageZoom = 1.5f;
            app.restoreZoomForActiveTab();
            if (app.zoomPercent() != 150 || !waitToolbarPolarity(true, "r4_restore_150.png"))
                return fail("restoreZoomForActiveTab(150%) did not update toolbar");
            app.settingsStore().data().defaultPageZoom = 1.0f;
            app.restoreZoomForActiveTab();
            if (app.zoomPercent() != 100 || !waitToolbarPolarity(false, "r4_restore_100.png"))
                return fail("restoreZoomForActiveTab(100%) did not restore toolbar");

            // A moving two-color band distinguishes real page rows from a single sampled tint.
            const auto bandPage = dir / "r4_pinch_bands.html";
            std::ofstream(bandPage) << R"HTML(<!doctype html><title>PinchBands</title>
<style>*{margin:0;padding:0}html,body{height:3000px}
body{background-color:white;background-image:linear-gradient(to right,#ad1010 50%,#1010ad 50%)}.top{height:96px;background:white}
.dark{background-color:#111;background-image:linear-gradient(to right,#ffbaba 50%,#babaff 50%)}.dark .top{background:#111}</style>
<div class="top"></div>)HTML";
            app.navigateActiveTab("file://" + bandPage.string());
            if (!until("PinchBands")) return fail("pinch bands page did not load");

            auto pinchAt = [&](ScrollPhase ph, float delta) {
                auto ev = InputEvent::signal(InputEvent::Magnify);
                ev.x = 600.f; ev.y = 500.f; ev.precise = true; ev.phase = ph; ev.magnification = delta;
                app.onInput(ev);
            };
            for (bool dark : {false, true}) {
                const auto& slot = app.activeWebSlotForTesting();
                app.executeActiveTabJs(dark ? "document.body.className='dark'" : "document.body.className=''");
                if (!waitToolbarPolarity(dark, "r4_pinch_rest.png"))
                    return fail("Pinch bands did not start with the expected toolbar");
                for (int k = 0; k < 15; ++k) drawFrame();
                int moves = 0;
                float lastSource = -1;
                bool stable = true, split = false;
                auto checkPinch = [&] {
                    const auto frame = drawFrame();
                    // The compositor can cross 1x before the viewport IPC
                    // arrives. Check the actual scale around the pinch anchor.
                    const auto& clip = frame.underlayPunchoutRect;
                    const float scale = clip.w / 1200.f;
                    const float top = Metrics::kToolbarHeight;
                    const bool shrinking = scale > 0 && scale < 1 &&
                        std::abs(clip.center().x - 600.f) < .5f &&
                        std::abs(clip.y - (500.f + (top - 500.f) * scale)) < .5f &&
                        std::abs(clip.h - (800.f - top) * scale) < .5f && app.toolbar().nativeToolbarBackdrop &&
                        slot.tab->nativeTopContentInset() == Metrics::kToolbarHeight;
                    if ((!liveInset(frame) && !shrinking) || slot.darkPage != dark ||
                        !frame.toolbarReflections.empty()) {
                        stable = false;
                    }
                    if (std::abs(lastSource - slot.viewport.y) > 1) ++moves;
                    lastSource = slot.viewport.y;
                    if (split || slot.viewportScale < 1.6f || slot.viewport.y < 145.f) return;
                    const auto img = compositor();
                    if (!img || img.height() < 10 || !nativeTint().blurred) return;
                    const auto px = img.pixels();
                    const size_t left = (size_t(img.width()) * 8 + img.width() / 4) * 4;
                    const size_t right = left + img.width() * 2;
                    split = px[left] > px[left + 2] + 4 && px[right + 2] > px[right] + 4;
                };
                pinchAt(ScrollPhase::Began, 0.f);
                for (int k = 0; k < 12; ++k) {
                    pinchAt(ScrollPhase::Changed, 0.05f);
                    checkPinch();
                }
                for (int i = 0; i < 50 && !split; ++i) checkPinch();
                for (int k = 0; k < 14; ++k) {
                    pinchAt(ScrollPhase::Changed, -0.05f);
                    checkPinch();
                }
                pinchAt(ScrollPhase::Ended, 0.f);
                std::cout << "Pinch dark=" << dark << " source changes=" << moves
                          << " split=" << split << " stable=" << stable << std::endl;
                if (!stable || !split || moves < 2) return fail("Pinch lost page detail or changed control appearance");
                if (!waitToolbarPolarity(dark, "r4_pinch_out.png") || slot.viewportScale > 1.05f)
                    return fail("Pinch did not restore the original toolbar");
            }
        }
        return 0;
    }
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "keyboard") {
        const auto page = dir / "keyboard.html";
        std::ofstream(page) << R"HTML(<!doctype html><title>Keyboard</title>
            <style>body {margin:0;height:2800px;background:linear-gradient(white,navy)}</style>
            <body><input id="field" style="position:fixed">
            <script>document.addEventListener('keydown', e => { if (window.block) e.preventDefault() })</script>)HTML";
        app.navigateActiveTab("file://" + page.string());
        if (!until("Keyboard")) return fail("Keyboard fixture did not load");
        const auto& slot = app.activeWebSlotForTesting();
        for (int i = 0; i < 30; ++i) draw();
        const float limit = slot.viewport.contentHeight - slot.viewport.height;
        if (limit < 1000) return fail("Keyboard fixture is not scrollable");
        // Measure the actual document, including delivery through the renderer.
        // An edge rebound alone cannot show a stalled or double-eased glide.
        for (bool line : {true, false}) {
            app.executeActiveTabJs("scrollTo(0,400)");
            for (int i = 0; i < 120 && std::abs(slot.viewport.y - 400) > 1; ++i) draw();
            if (std::abs(slot.viewport.y - 400) > 1) return fail("Keyboard glide origin not reached");
            auto key = InputEvent::signal(InputEvent::KeyDown);
            key.keyCode = line ? KeyCode::DownArrow : 49u;
            key.ch = line ? 0 : ' ';
            app.onInput(key);
            int moves = 0;
            float previous = 400, largest = 0;
            for (int i = 0; i < 42; ++i) {
                draw();
                const float step = slot.viewport.y - previous;
                if (step < -.5f) return fail("Keyboard glide reversed mid-page");
                if (step > .1f) ++moves;
                largest = std::max(largest, step);
                previous = slot.viewport.y;
            }
            const float distance = previous - 400;
            std::cout << "Keyboard line=" << line << " distance=" << distance << " moves=" << moves
                      << " largest=" << largest << std::endl;
            if (moves < (line ? 3 : 6) || largest > distance * .55f ||
                (line ? std::abs(distance - 40) > 1 : distance < 500))
                return fail("Keyboard glide stalled or lost travel");
        }
        for (bool up : {false, true}) for (bool line : {true, false}) {
            auto key = InputEvent::signal(InputEvent::KeyDown);
            key.keyCode = line ? (up ? KeyCode::UpArrow : KeyCode::DownArrow) : 49u;
            key.ch = line ? 0 : ' ';
            key.shift = !line && up;
            const float room = line ? 20 : 180;
            const float from = up ? room : limit - room;
            app.executeActiveTabJs("scrollTo(0," + std::to_string(from) + ")");
            for (int i = 0; i < 120 && std::abs(slot.viewport.y - from) > 1; ++i) draw();
            if (std::abs(slot.viewport.y - from) > 1) return fail("Keyboard scroll origin not reached");
            const auto rest = draw();
            for (int tap = 0; tap < 2; ++tap) {
                app.onInput(key);
                float peak = 0, gap = 0;
                for (int i = 0; i < 75; ++i) {
                    const auto rect = draw();
                    if (rect.w != rest.w) return fail("Lost native page while scrolling by keyboard");
                    gap = up ? std::max(0.f, rect.y - Metrics::kToolbarHeight) : rest.bottom() - rect.bottom();
                    if (gap > .5f && std::abs(slot.viewport.y - (up ? 0 : limit)) > 1)
                        return fail("Keyboard bounce began before the page reached the edge");
                    peak = std::max(peak, gap);
                }
                std::cout << "Keyboard up=" << up << " line=" << line << " tap=" << tap << " peak=" << peak << std::endl;
                if (peak < 3 || gap > .5f) return fail("Missing or unsettled keyboard rebound");
            }
        }
        for (auto script : {"field.focus()", "field.blur();window.block=true"}) {
            app.executeActiveTabJs(script);
            for (int i = 0; i < 5; ++i) draw();
            const auto rest = draw();
            auto key = InputEvent::signal(InputEvent::KeyDown);
            key.keyCode = KeyCode::UpArrow;
            app.onInput(key);
            for (int i = 0; i < 30; ++i)
                if (draw().y > rest.y + .5f) return fail("Keyboard bounce stole a page or input key");
        }
        // A fixed root can contain a scrolling body and a full-height
        // wrapper whose visible overflow is painted by that body.
        const auto bodyPage = dir / "keyboard-body.html";
        std::ofstream(bodyPage) << R"HTML(<!doctype html><title>Body scroll</title>
            <style>html {height:100%;overflow:hidden} body {height:100%;overflow:auto;margin:0}
            .wrapper {height:100%} main {height:9000px}</style>
            <body><div class="wrapper"><main></main></div>
            <script>
            window.repeats = 0;
            addEventListener('keydown', e => { if (e.repeat) ++repeats; });
            </script></body>)HTML";
        app.navigateActiveTab("file://" + bodyPage.string());
        if (!until("Body scroll")) return fail("Body scroll fixture did not load");
        for (bool line : {false, true}) for (bool up : {false, true}) {
            app.executeActiveTabJs("repeats=0; document.body.scrollTop=4200");
            for (int i = 0; i < 90 && std::abs(slot.viewport.y - 4200) > 1; ++i) draw();
            if (std::abs(slot.viewport.y - 4200) > 1) return fail("Body scroll origin not reached");
            auto key = InputEvent::signal(InputEvent::KeyDown);
            key.keyCode = line ? (up ? KeyCode::UpArrow : KeyCode::DownArrow) : 49u;
            key.ch = line ? 0 : ' ';
            key.shift = up && !line;
            sendScrollKey(app, key, false);
            for (int i = 0; i < 32; ++i) draw();
            const float first = slot.viewport.y;
            const float sign = up ? -1.f : 1.f;
            if (sign * (first - 4200) < (line ? 30 : 500)) return fail("First key did not move the body");
            for (int repeat = 0; repeat < 3; ++repeat) {
                sendScrollKey(app, key, true);
                for (int i = 0; i < 3; ++i) draw();
            }
            for (int i = 0; i < 34; ++i) draw();
            const float extra = sign * (slot.viewport.y - first);
            std::cout << "Body repeat up=" << up << " line=" << line << " travel=" << extra << std::endl;
            if (extra < (line ? 100 : 1500)) return fail("Held key stopped after its first body scroll");
            app.executeActiveTabJs("document.title = repeats === 3 && scrollY === 0 && Math.abs(document.body.scrollTop - " +
                                   std::to_string(slot.viewport.y) + ") < 1 ? 'Repeated' : 'Wrong target'");
            if (!until("Repeated")) return fail("Key repeat lost the body target");
            app.executeActiveTabJs("document.title='Body scroll'");
            if (!until("Body scroll")) return fail("Body title did not reset");
        }
        return 0;
    }
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "toolbar-motion") {
        // Moving content behind a sticky header, with a playing video above
        // the viewport. Check the actual toolbar pixels between CEF paints.
        renderer.resize(2400, 1600, 2);
        const auto page = dir / "toolbar-motion.html";
        std::ofstream(page) << R"HTML(<!doctype html><title>Loading</title>
            <style>body {margin:0;height:9000px;background:repeating-linear-gradient(#e32c20,#1256dc 120px,#e32c20 240px)}
              header {position:sticky;top:0;height:90px;background:white}
              video {position:absolute;left:0;top:32px;width:320px;height:180px}</style>
            <body><header></header><video id="v" muted autoplay playsinline></video><script>
              const c=document.createElement('canvas'), g=c.getContext('2d');
              const paint=setInterval(()=>{g.fillStyle='#404040';g.fillRect(0,0,300,150);
                  g.fillStyle='white';g.fillRect((Date.now()/10)%270,60,30,30)},33);
              v.onplaying=()=>document.title='Playing';
              v.srcObject=c.captureStream(30);
            </script>)HTML";
        app.navigateActiveTab("file://" + page.string());
        if (!until("Playing")) return fail("Toolbar video did not play");
        const auto& slot = app.activeWebSlotForTesting();
        // A progress strip crosses the snapshot's sample rows. A video
        // page's fixed header should still determine both ink and tint.
        for (bool dark : {true, false}) {
            app.executeActiveTabJs(dark
                ? "document.querySelector('header').style.cssText='background:#404040;box-shadow:inset 0 9px white'"
                : "document.querySelector('header').style.cssText='background:white;box-shadow:inset 0 9px #191919'");
            for (int i = 0; i < 120; ++i) {
                draw();
                if (slot.hasPlayableVideo && slot.hasDomFixedHeader && (slot.domFixedHeaderColor.x < .5f) == dark)
                    break;
                if (i == 119) return fail("Missing fixed video header");
            }
            for (int i = 0; i < 45; ++i) draw();
            const auto frame = drawFrame();
            const auto tint = nativeTint();
            if (!liveInset(frame) || tint.alpha < .99f || tint.blurred)
                return fail("Opaque video header exposed the page through the toolbar");
            const int mean = int(tint.r * 255);
            std::cout << "Video toolbar header=" << slot.domFixedHeaderColor.x << " dark=" << slot.darkPage
                      << " rendered=" << mean << std::endl;
            if (slot.darkPage != dark || (dark ? mean > 100 : mean < 175))
                return fail("Video toolbar background and controls disagree with the fixed header");
        }
        // A translucent backing need not occlude page paints to supply a
        // solid toolbar. The transparent controls above it do not supply
        // the color. Exercise both an absolute child and a fixed sibling.
        if (!slot.hasFullWidthOpaqueStickyHeader || !slot.stickyHeaderSettled)
            return fail("Opaque video header did not settle");
        for (int i = 0; i < 120 && macWatchingNativePaintsForTesting(*slot.tab); ++i) draw();
        if (macWatchingNativePaintsForTesting(*slot.tab))
            return fail("Settled opaque video header kept streaming compositor updates");
        app.executeActiveTabJs(R"JS(
            let mast = document.querySelector('header');
            mast.style.cssText='position:fixed;inset:0 0 auto;height:56px;background:transparent;z-index:2';
            const backing = document.createElement('div');
            backing.style.cssText='position:absolute;inset:0;background:rgba(255,255,255,.9)';
            mast.append(backing);
            mast.insertAdjacentHTML('beforeend','<div style="position:relative;height:100%"><input style="margin-top:8px"></div>');
            scrollTo(0,260);
        )JS");
        for (bool sibling : {false, true}) {
            if (sibling) app.executeActiveTabJs(
                "backing.style.cssText+=';position:fixed;bottom:auto;height:56px;z-index:1;background:rgba(15,15,15,.9)';"
                "mast.before(backing);scrollTo(0,480)");
            int settled = 0;
            for (int i = 0; i < 120 && settled < 20; ++i) {
                const auto frame = drawFrame();
                const auto tint = nativeTint();
                const bool matches = slot.viewport.y >= 260 && !slot.hasFullWidthOpaqueStickyHeader &&
                    liveInset(frame) && !tint.blurred && tint.alpha >= .99f &&
                    (sibling ? tint.r < .1f : tint.r > .98f);
                settled = matches ? settled + 1 : 0;
            }
            if (settled < 20) return fail("Separate translucent video header exposed the scrolling player");
            if (!macWatchingNativePaintsForTesting(*slot.tab))
                return fail("Translucent video header did not resume compositor updates");
            if (sibling) break;

            // Mount a fresh owner for each geometry. An existing owner can
            // retain its previous fill even after its backing fades out.
            struct BackingCase {
                const char* css;
                bool extend;
            };
            constexpr BackingCase cases[] = {
                {"background:transparent;backdrop-filter:blur(12px)", false},
                {"height:14px", true},
                {"height:4px", false},
                {"width:93%;margin:auto", true},
                {"width:75%;margin:auto", false},
                {"border-radius:15px", true},
                {"top:12px", false},
                {"background:rgba(18,52,86,.9)", true},
                {"background:rgba(18,52,86,.9);backdrop-filter:blur(48px)", false},
                {"display:none", false},
                {"display:block", true},
            };
            for (const auto& test : cases) {
                app.executeActiveTabJs(std::string("(()=>{const next=mast.cloneNode(false);"
                    "next.append(...mast.childNodes);mast.replaceWith(next);mast=next;})();"
                    "backing.style.cssText='position:absolute;inset:0;background:#123456;")
                    + test.css + "'");
                int stable = 0;
                for (int i = 0; i < 90 && stable < 6; ++i) {
                    const auto frame = drawFrame();
                    const auto tint = nativeTint();
                    const bool matches = liveInset(frame) && slot.extendsTopColor == test.extend &&
                        (test.extend ? (!tint.blurred && tint.alpha >= .99f &&
                            std::abs(tint.r * 255 - 18) < 5) : tint.blurred);
                    stable = matches ? stable + 1 : 0;
                }
                if (stable < 6) {
                    std::cerr << "Video backing: " << test.css << std::endl;
                    return fail("Changing only the backing left a stale toolbar material");
                }
            }
        }
        // With the painted layer removed the inset must move independently.
        app.executeActiveTabJs("backing.remove();mast.replaceChildren();"
            "mast.style.cssText='background:transparent;border-bottom:1px solid silver;box-sizing:border-box'");
        for (int scale : {1, 2}) {
            slot.tab->setPageScale(float(scale));
            app.executeActiveTabJs("scrollTo(0,0);document.title='Origin'");
            for (int i = 0; i < 40; ++i) {
                const auto visible = draw();
                if (visible.w > 0 && (visible.y != 0 || visible.bottom() != 800))
                    return fail("Changing material or zoom moved the native page edge");
            }
            app.executeActiveTabJs("scrollTo(0,230)");
            for (int i = 0; i < 50; ++i) draw();
            if (!app.activeTabHasPlayableVideo() || slot.hasFullWidthOpaqueStickyHeader ||
                std::abs(slot.viewport.scale - scale) > .02f ||
                std::abs(slot.viewport.y - 230) > 1 || slot.viewport.fixedHeaderHeight < 89)
                return fail("Missing toolbar motion preconditions");
            app.executeActiveTabJs(R"JS((()=>{
                let n=0;
                function step() {
                    scrollTo(0,230+8*(96-Math.abs(++n-96)));
                    if(n<192) requestAnimationFrame(step); else document.title='Done';
                }
                requestAnimationFrame(step);
            })())JS");
            int moves = 0;
            float lastY = -1;
            for (int i = 0; i < 900 && title() != "Done"; ++i) {
                const auto frame = drawFrame();
                if (!liveInset(frame) || !nativeTint().blurred)
                    return fail("Video scroll disconnected the native document from the glass");
                if (lastY >= 0 && lastY != slot.viewport.y) ++moves;
                lastY = slot.viewport.y;
            }
            if (title() != "Done" || moves < 20) return fail("Video toolbar motion stopped");
            // Probe at known positions in both directions. A retained strip
            // cannot predict these jumps when the next paint skips a band.
            for (int y : {360, 725, 1080, 725, 360}) {
                app.executeActiveTabJs("scrollTo(0," + std::to_string(y) + ")");
                for (int i = 0; i < 100 && std::abs(slot.viewport.y - y) > 1; ++i) draw();
                const auto image = compositor();
                if (!image || image.height() != 1600 || !liveInset(drawFrame()))
                    return fail("Missing full compositor surface");
                auto px = image.pixels();
                for (int row : {12, 48, 92}) {
                    const float cssY = y + (row + .5f - 104) / (2 * scale);
                    const float red = 18 + 209 * std::abs(std::fmod(cssY, 240.f) - 120) / 120;
                    const int actual = px[(row * image.width() + image.width() * 7 / 10) * 4];
                    if (std::abs(actual - red) > 15) {
                        std::cerr << "Inset y=" << y << " row=" << row << " scale=" << scale
                                  << " expected=" << red << " actual=" << actual << '\n';
                        return fail("Inset pixels lost their document position");
                    }
                }
            }
            const bool dark = slot.darkPage;
            gesture(InputEvent::Magnify, ScrollPhase::Began, 0);
            const auto pickup = drawFrame();
            gesture(InputEvent::Magnify, ScrollPhase::Cancelled, 0);
            if (slot.darkPage != dark || !liveInset(pickup))
                return fail("Pinch pickup lost the live inset or changed appearance");
        }
        app.executeActiveTabJs("clearInterval(paint);v.srcObject.getTracks().forEach(t=>t.stop());v.srcObject=null");
        for (int i = 0; i < 12; ++i) draw();

        // A full-width navigation bar can have exactly the same color as
        // the feed. Its controls may live inside a web component. Check the
        // native material on every frame, including the fast scroll probes.
        const auto feed = dir / "feed.html";
        std::ofstream(feed) << R"HTML(<!doctype html><title>Feed</title>
            <style>
              body {margin:0;background:white;--panel:white}
              main {margin:auto;width:48%;height:5000px;
                    background:repeating-linear-gradient(#131313 0 200px,#ed7011 200px 400px)}
              aside {position:fixed;left:0;top:56px;bottom:0;width:20%;background:var(--panel)}
            </style>
            <feed-app></feed-app><aside></aside><main></main>
            <script>
              const root = document.querySelector('feed-app').attachShadow({mode:'open'});
              root.innerHTML = '<nav style="position:fixed;inset:0 0 auto;height:56px;background:var(--panel);z-index:2"><input type="search"></nav>';
              const bar = root.querySelector('nav');
              function sweep() {
                let n = 0;
                function step() {
                  scrollTo(0,310 + 14 * (48 - Math.abs(++n - 48)));
                  if (n < 96) requestAnimationFrame(step);
                  else document.title = 'Returned';
                }
                requestAnimationFrame(step);
              }
            </script>)HTML";
        app.navigateActiveTab("file://" + feed.string());
        if (!until("Feed")) return fail("Feed did not load");
        auto checkFeed = [&](bool solid, bool dark) {
            const auto frame = drawFrame();
            const auto tint = nativeTint();
            return liveInset(frame) && tint.blurred != solid &&
                std::abs(tint.alpha - (solid ? 1.f : .84f)) < .005f &&
                (dark ? tint.r < .12f : tint.r > .98f);
        };
        auto waitFeed = [&](bool solid, bool dark = false) {
            int consecutive = 0;
            for (int i = 0; i < 120; ++i) {
                consecutive = checkFeed(solid, dark) ? consecutive + 1 : 0;
                if (consecutive >= 15) return true;
            }
            return false;
        };
        if (!waitFeed(true)) return fail("Feed navigation was not solid at the origin");
        app.executeActiveTabJs("sweep()");
        int changes = 0;
        float previous = 0;
        for (int i = 0; i < 500 && title() != "Returned"; ++i) {
            if (!checkFeed(true, false)) return fail("A feed card flashed through pinned navigation");
            if (slot.viewport.y != previous) ++changes;
            previous = slot.viewport.y;
        }
        if (changes < 12 || title() != "Returned" || !waitFeed(true))
            return fail("Feed failed to return to opaque navigation");
        app.executeActiveTabJs("document.querySelector('aside').remove();scrollTo(0,520)");
        if (!waitFeed(true)) return fail("Closing the sidebar exposed the feed");
        app.executeActiveTabJs("document.body.style.cssText='background:#0e1113;--panel:#0e1113';scrollTo(0,720)");
        if (!waitFeed(true, true)) return fail("Dark navigation exposed the feed");
        app.settingsStore().data().refractiveGlassToolbar = true;
        if (!waitFeed(true, true)) return fail("Refractive toolbar exposed pinned feed content");
        app.settingsStore().data().refractiveGlassToolbar = false;
        app.executeActiveTabJs("bar.style.display='none'");
        if (!waitFeed(false, true)) return fail("Hidden navigation left a solid cover at the same offset");
        app.executeActiveTabJs("bar.style.display='block'");
        if (!waitFeed(true, true)) return fail("Restoring navigation required a scroll");
        app.executeActiveTabJs("document.body.style.cssText='';bar.style.background='#ffffff88'");
        if (!waitFeed(true)) return fail("Translucent navigation did not blend with the page canvas");
        app.executeActiveTabJs("bar.style.background='transparent'");
        if (!waitFeed(true)) return fail("Fading the navigation discarded its last painted color");
        app.executeActiveTabJs("bar.style.transform='translateY(-100%)'");
        if (!waitFeed(true)) return fail("Translating the navigation discarded its last painted color");
        app.executeActiveTabJs("bar.style.display='none'");
        if (!waitFeed(false)) return fail("A header without a layout box retained its color");
        app.executeActiveTabJs("bar.style.display='block';bar.style.transform='none'");
        if (!waitFeed(false)) return fail("Newly visible transparent controls hid the live inset");
        app.executeActiveTabJs("bar.style.background='white';scrollTo(0,980)");
        if (!waitFeed(true)) return fail("Restored navigation leaked feed colors");
        app.executeActiveTabJs("bar.remove();scrollTo(0,1050)");
        if (!waitFeed(false)) return fail("Removing navigation left an opaque cover");
        return 0;
    }
    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "toolbar") {
        // A wide pale card can dominate the pixel sampler even though the
        // gutter is white and a smaller image is scrolling beside it.
        renderer.resize(2400, 1600, 2);
        const auto columns = dir / "columns.html";
        std::ofstream(columns) << R"HTML(<!doctype html><title>Columns</title>
            <style>
              body {margin:0;height:2400px;background:white}
              aside,main {position:absolute;top:120px;height:200px}
              aside {left:60px;width:200px;background:linear-gradient(90deg,
                     #f0f0f0 48px,#cb6e8c 48px 96px,#f0f0f0 96px)}
              main {left:300px;right:40px;background:#ddf4ff}
            </style><aside></aside><main></main>)HTML";
        app.navigateActiveTab("file://" + columns.string());
        if (!until("Columns")) return fail("Missing toolbar color columns");
        for (int y : {0, 220, 420, 220, 0}) {
            app.executeActiveTabJs("scrollTo(0," + std::to_string(y) + ")");
            DrawList frame;
            for (int i = 0; i < 120; ++i) {
                frame = drawFrame();
                const auto& slot = app.activeWebSlotForTesting();
                // Check the first frame past the card for trailing color.
                // At the other stops also allow the full-width tint to settle.
                if (slot.viewport.y == y && slot.frame && (y == 420 || i >= 35)) break;
                if (i == 119) return fail("Column scroll did not settle");
            }
            if (!liveInset(frame)) return fail("The page stopped at the toolbar boundary");
            if (std::none_of(frame.uiMainRects.begin(), frame.uiMainRects.end(), [](const auto& rect) {
                    return rect.clipRect.y == Metrics::kToolbarHeight && rect.clipRect.w == .5f &&
                           rect.clipRect.z >= 1199 && std::abs(rect.fillColor.w - .10f) < .001f;
                })) return fail("Missing single-pixel divider at the document edge");
            const auto image = compositor();
            if (!image || image.width() != 2400 || image.height() != 1600)
                return fail("Cannot read uncropped scrolling columns");
            const auto pixels = image.pixels();
            auto rgb = [&](int x) { return pixels.data() + (8 * image.width() + x * 2) * 4; };
            auto pink = [&](int x) { return int(rgb(x)[0]) - rgb(x)[1]; };
            auto blue = [&](int x) { return int(rgb(x)[2]) - rgb(x)[0]; };
            std::cout << "Columns y=" << y << " gutter=" << blue(32) << " pink=" << pink(132)
                      << " edge=" << pink(162) << " gray=" << pink(180) << " card=" << blue(800) << std::endl;
            if (std::abs(blue(32)) > 2 || std::abs(blue(180)) > 2)
                return fail("The card tinted the gutter or adjacent image");
            if (y == 220) {
                if (std::abs(pink(132) - 93) > 6 || std::abs(blue(800) - 34) > 6 ||
                    std::abs(pink(162)) > 4 || !nativeTint().blurred || nativeTint().alpha >= 1 ||
                    std::abs(nativeTint().blurRadius - 6.f) > .25f)
                    return fail("The native glass lost the underlying column colors");
            } else if (std::abs(pink(132)) > 2 || std::abs(blue(800)) > 2) {
                return fail("The toolbar retained colors after the columns scrolled away");
            }
        }
        app.executeActiveTabJs("document.body.style.background='#f5f7fb radial-gradient(ellipse at 20% 0%,#dfebff,transparent 65%) fixed'");
        for (int i = 0; i < 120; ++i) {
            const auto frame = drawFrame();
            const auto tint = nativeTint();
            if (liveInset(frame) && !tint.blurred && tint.alpha >= .99f &&
                std::abs(tint.r * 255 - 245) < 1 && std::abs(tint.g * 255 - 247) < 1 &&
                std::abs(tint.b * 255 - 251) < 1) {
                if (std::none_of(frame.texts.begin(), frame.texts.end(), [](const auto& label) {
                        return label.text == "sf:safari" && label.sizePt == 13 && label.y < Metrics::kToolbarHeight;
                    })) return fail("A generated domain icon masked the local file compass");
                break;
            }
            if (i == 119) return fail("A translucent root gradient bled into the resting toolbar");
        }
        // Two pinned navigation rows cover the moving cards. Inspect the
        // composited frost above the controls, including the return trip.
        const auto page = dir / "toolbar.html";
        std::ofstream(page) << R"HTML(<!doctype html><title>Cards</title>
            <style>
              body {margin:0;height:3000px;background:white}
              header,nav {position:fixed;left:0;right:0;background:white;z-index:1}
              header {top:0;height:74px}
              .translucent header {background:rgba(255,255,255,.92)}
              nav {top:74px;height:36px;background:#135bda}
              main {position:absolute;top:160px;width:100%;height:80px;
                    background:linear-gradient(90deg,#4285f4 50%,#48e05e 50%)}
              section {position:fixed;top:110px;right:26px;width:376px;height:268px;background:white}
            </style><header></header><nav></nav><main></main><section>Fixed panel</section>)HTML";
        app.navigateActiveTab("file://" + page.string());
        if (!until("Cards")) return fail("Pinned navigation fixture did not load");
        // A title can arrive before the first native snapshot. Wait until
        // the pixels that will scroll out of sight have actually been painted.
        auto originPainted = [&](int headerHeight) {
            std::vector<uint8_t> rows;
            uint64_t checked = 0;
            for (int i = 0; i < 150; ++i) {
                draw();
                const auto& slot = app.activeWebSlotForTesting();
                const auto& image = slot.frame;
                if (slot.viewport.y != 0 || slot.viewport.fixedHeaderHeight != headerHeight ||
                    image.width() != 2400 || image.revision() == checked) continue;
                checked = image.revision();
                if (!image.readTopRowsRGBA(341, rows)) continue;
                const auto at = (340 * 2400 + 600) * 4;
                if (std::abs(int(rows[at]) - int(rows[at + 2])) > 40) return true;
            }
            return false;
        };
        if (!originPainted(110)) return fail("Missing initial painted cards");
        const auto rest = draw();
        auto checkReveal = [&](bool expectSpinner) {
            const auto frame = drawFrame();
            bool hasSpinner = false;
            for (const auto& image : frame.images) {
                if (image.style.layer == ImageLayer::Backdrop && image.image.width() == 96 &&
                    image.image.height() == 96 && std::abs(image.frame.center().x - 600) < 1 &&
                    image.frame.y < 110) {
                    if (!image.afterRects || image.afterRects > frame.backdropRects.size()) return false;
                    const auto& gap = frame.backdropRects[image.afterRects - 1];
                    const auto& clip = image.style.clipRect;
                    if (gap.fillColor.w < 1 || gap.y != Metrics::kToolbarHeight || gap.w != rest.w ||
                        clip.y != gap.y || clip.w > gap.h ||
                        gap.y + gap.h > frame.underlayPunchoutRect.y + .01f) return false;
                    hasSpinner = true;
                }
            }
            return hasSpinner == expectSpinner && !app.isActiveWebLoading() && title() == "Cards";
        };
        gesture(InputEvent::Scroll, ScrollPhase::MayBegin, 0);
        gesture(InputEvent::Scroll, ScrollPhase::Began, 0, 16);
        if (!checkReveal(false) || gesture(InputEvent::Scroll, ScrollPhase::Changed, 0, 33).y <= Metrics::kToolbarHeight + 20 ||
            !checkReveal(true)) return fail("Direct pull did not reveal the spinner before reload");
        gesture(InputEvent::Scroll, ScrollPhase::Changed, 0, -33);
        if (!checkReveal(false)) return fail("Reversing the pull did not hide the preview");
        gesture(InputEvent::Scroll, ScrollPhase::Ended, 0);
        gesture(InputEvent::Scroll, ScrollPhase::MomentumBegan, 0, 48);
        for (int i = 0; i < 6; ++i) {
            gesture(InputEvent::Scroll, ScrollPhase::MomentumChanged, 0, 36);
            if (!checkReveal(false)) return fail("Momentum drew a refresh spinner");
        }
        gesture(InputEvent::Scroll, ScrollPhase::MomentumEnded, 0);
        for (int i = 0; i < 110; ++i)
            if (!checkReveal(false)) return fail("Overscroll return drew a refresh spinner");
        if (std::abs(draw().y - rest.y) > .5f) return fail("Overscroll did not settle");
        // Expand the fixed header while scrolling, then repeat under a
        // sticky header. An inline wrapper has no scroll containment box.
        enum Action { Opaque, Reveal, ShowNav, HideNav, MountSticky, CanvasNav, ContrastNav };
        struct Step { int y; Action action = ShowNav; };
        const Step steps[] = {{0, Opaque}, {224, Opaque}, {0, Reveal}, {118}, {224}, {320}, {224}, {0}, {32, HideNav}, {224},
                              {0, MountSticky}, {118}, {224}, {320}, {224}, {0},
                              {0, CanvasNav}, {118, CanvasNav}, {224, CanvasNav}, {320, CanvasNav},
                              {224, CanvasNav}, {224, ContrastNav}, {0, CanvasNav}};
        for (auto [y, action] : steps) {
            if (action == Reveal)
                app.executeActiveTabJs("document.body.classList.add('translucent')");
            if (action == MountSticky) {
                app.executeActiveTabJs(R"JS((()=>{
                    const header = document.querySelector('header');
                    const wrapper = document.createElement('span');
                    header.replaceWith(wrapper);
                    wrapper.append(header);
                    header.style.cssText = 'position:sticky;top:0;height:104px';
                    const nav = document.querySelector('nav');
                    nav.style.cssText = 'position:static;height:60px;background:transparent';
                    header.append(nav);
                })())JS");
            }
            // The same sticky box grows a second row. A scripted scroll
            // can pick up a change of backing at the same offset.
            if (action == CanvasNav || action == ContrastNav) {
                app.executeActiveTabJs("document.body.classList.remove('translucent');"
                    "document.querySelector('nav').style.cssText='position:absolute;top:60px;"
                    "background:#e32824;height:" + std::string(y ? "45px" : "0") + "';"
                    "document.querySelector('header').style.cssText='position:sticky;top:0;height:" +
                    std::string(y ? "105px" : "60px") + ";background:" +
                    (action == CanvasNav ? "white" : "#333") + "'");
            }
            app.executeActiveTabJs("document.querySelector('nav').hidden=" + std::string(action == HideNav ? "true" : "false") +
                "; scrollTo(0," + std::to_string(y) +
                "); requestAnimationFrame(()=>document.title='Row '+scrollY)");
            if (!until(("Row " + std::to_string(y)).c_str())) return fail("Card scroll did not settle");
            for (int i = 0; i < 30; ++i) draw();
            const auto& slot = app.activeWebSlotForTesting();
            const bool opaque = action == Opaque || action == CanvasNav || action == ContrastNav;
            if (!slot.hasDomFixedHeader || slot.hasFullWidthOpaqueStickyHeader != opaque ||
                slot.stickyHeaderSettled != opaque)
                return fail("Changing the header backing did not update the pinned row metrics");
            if (action == CanvasNav && (slot.domFixedHeaderColor.w < .99f ||
                slot.viewport.fixedHeaderHeight != (y ? 105 : 60)))
                return fail("Live toolbar lost the opaque navigation row or its height");
            DrawList frame;
            app.buildDrawList(frame, renderer);
            const auto tint = nativeTint();
            if (!liveInset(frame) || tint.blurred || std::abs(tint.alpha - 1.f) > .005f)
                return fail("Header selected the wrong native toolbar backing");
            if (action == ContrastNav) {
                if (std::abs(tint.r - .2f) > .02f || !slot.darkPage)
                    return fail("Scripted scroll lost a change of header color");
            } else if (y > 0 && (tint.r < .98f || tint.g < .98f || tint.b < .98f || slot.darkPage))
                return fail("Docked navigation recolored the inset or inverted the controls");
            const auto image = compositor();
            if (!image || image.height() != 1600) return fail("Cannot read the live inset above the header");
            const auto pixels = image.pixels();
            auto chroma = [&](int eighth, int channel) {
                const size_t at = (size_t(image.height() / 160) * image.width() + image.width() * eighth / 8) * 4;
                return int(pixels[at + channel]) - int(pixels[at]);
            };
            const int blue = chroma(2, 2), green = chroma(7, 1);
            std::cout << "Toolbar at " << y << " blue " << blue << " green " << green << '\n';
            if (y == 224) {
                if (blue < 10 || green < 10) return fail("Cards did not emerge above both pinned rows");
            } else if (std::abs(blue) > 6 || std::abs(green) > 6) {
                return fail("Pinned navigation or stale card leaked into the toolbar");
            }
        }
        // A user scroll keeps a resized header's color. A remount releases
        // it, even with identical dimensions and a logo at the same point.
        const auto footer = dir / "footer.html";
        std::ofstream(footer) << R"HTML(<!doctype html><title>Footer</title>
            <style>
              body {margin:0;background:white}
              header {position:sticky;top:0;height:61px;background:white}
              header span {display:block;margin-left:12%;width:20%;height:60px;
                           background:linear-gradient(90deg,transparent,transparent)}
              main {height:2300px;background:linear-gradient(90deg,#180d06 55%,#feb536 55%)}
              footer {height:480px}
            </style><header><span>Logo</span></header><main></main><footer></footer>
            <script>
              // The travel navigation remounts when the search field appears.
              onscroll = () => {
                const h = document.querySelector('header');
                if (h.hasAttribute('compact') === (scrollY > 0)) return;
                if (window.resizeOnly) {
                  h.style.height = scrollY > 0 ? '105px' : '61px';
                  h.toggleAttribute('compact', scrollY > 0);
                  return;
                }
                const next = h.cloneNode(true);
                next.toggleAttribute('compact', scrollY > 0);
                h.replaceWith(next);
              };
            </script>)HTML";
        app.toolbar().newTab();
        app.navigateActiveTab("file://" + footer.string());
        if (!until("Footer")) return fail("Footer page did not load");
        auto footerGlass = [&](const DrawList& frame) {
            const auto tint = nativeTint();
            return liveInset(frame) && tint.blurred && std::abs(tint.alpha - .84f) < .005f;
        };
        for (bool resized : {true, false}) {
            app.executeActiveTabJs(resized ? "window.resizeOnly=true" : "window.resizeOnly=false");
            for (int i = 0; i < 25; ++i) draw();
            const auto& tab = app.activeWebSlotForTesting();
            if (tab.viewport.y > 1 || !tab.extendsTopColor) return fail("Missing header at the origin");
            tab.tab->sendMouseWheel(600, 400, 0, -360);
            int stable = 0;
            for (int i = 0; i < 120 && stable < 12; ++i) {
                const auto frame = drawFrame();
                const bool matches = tab.viewport.y > 100 && tab.viewport.fixedHeaderHeight == (resized ? 105 : 61) &&
                    (resized ? (liveInset(frame) && !nativeTint().blurred && tab.extendsTopColor) : footerGlass(frame));
                stable = matches ? stable + 1 : 0;
            }
            if (stable < 12) {
                std::cerr << "Scroll y=" << tab.viewport.y << " height=" << tab.viewport.fixedHeaderHeight
                          << " extended=" << tab.extendsTopColor << " blurred=" << nativeTint().blurred << '\n';
                return fail(resized ? "Resizing a header released its color" :
                    "A replacement header covered the live inset during user scroll");
            }
            if (resized) {
                app.executeActiveTabJs("scrollTo(0,0)");
                for (int i = 0; i < 100; ++i) {
                    draw();
                    if (tab.viewport.y <= 1 && tab.viewport.fixedHeaderHeight == 61 && tab.extendsTopColor) break;
                    if (i == 99) return fail("Resized header did not return to its initial layout");
                }
            }
        }
        for (int d : {0, 269, 0}) {
            app.executeActiveTabJs("scrollTo(0,document.documentElement.scrollHeight-innerHeight-" +
                std::to_string(d) + ")");
            int settled = 0;
            for (int i = 0; i < 120 && settled < 35; ++i) {
                const auto frame = drawFrame();
                const auto& v = app.activeWebSlotForTesting().viewport;
                if (v.y < 1000 || v.fixedHeaderHeight != 61) continue;
                if (!footerGlass(frame))
                    return fail("Decorated navigation covered the inset while scrolling or settling");
                settled = std::abs(v.contentHeight - v.y - v.height - d) <= 1 ? settled + 1 : 0;
            }
            if (settled < 35) return fail("Footer did not settle at the requested offset");
            const auto image = compositor();
            if (!image || image.width() != 2400 || image.height() != 1600)
                return fail("Missing footer compositor frame");
            const auto pixels = image.pixels();
            const auto red = [&](int x) { return pixels[(20 * image.width() + x) * 4]; };
            if (red(600) > 45 || red(1800) < 230)
                return fail("Footer artwork did not extend under the toolbar");
        }
        gesture(InputEvent::Scroll, ScrollPhase::MayBegin, 0);
        gesture(InputEvent::Scroll, ScrollPhase::Began, 0, -36);
        for (int i = 0; i < 12; ++i) {
            gesture(InputEvent::Scroll, ScrollPhase::Changed, 0, -64);
            if (!footerGlass(drawFrame())) return fail("Bottom stretch hid the native toolbar glass");
        }
        gesture(InputEvent::Scroll, ScrollPhase::Ended, 0);
        for (int i = 0; i < 65; ++i)
            if (!footerGlass(drawFrame())) return fail("Bottom return hid the native toolbar glass");
        app.executeActiveTabJs("scrollTo(0,0)");
        for (int i = 0; i < 90; ++i) {
            draw();
            const auto tint = nativeTint();
            if (tint.blurred) {
                if (i == 89) return fail("Missing solid navigation at the page origin");
                continue;
            }
            if (tint.animating || tint.alpha < .99f)
                return fail("Filter was removed before the toolbar became opaque");
            break;
        }
        // The same foreground decoration must also leave a distinct
        // masthead dark. A patterned backing has no uniform tint to extend.
        app.executeActiveTabJs("onscroll=null;document.querySelector('header').style.background='#191919'");
        for (int i = 0; i < 90; ++i) {
            draw();
            if (nativeTint().r < .15f && app.activeWebSlotForTesting().hasDomFixedHeader) break;
            if (i == 89) return fail("A logo vetoed the dark masthead color");
        }
        app.executeActiveTabJs("scrollTo(0,document.body.scrollHeight)");
        for (int i = 0; i < 40; ++i) {
            draw();
            const auto tint = nativeTint();
            if (tint.blurred || tint.r > .15f || tint.alpha < .99f)
                return fail("Dark masthead changed while scrolling or settling");
        }
        app.executeActiveTabJs("document.querySelector('header').style.background='linear-gradient(90deg,white,silver)'");
        for (int i = 0; i < 90; ++i) {
            const auto frame = drawFrame();
            const auto& slot = app.activeWebSlotForTesting();
            if (slot.viewport.y > 1000 && slot.hasFullWidthOpaqueStickyHeader &&
                !slot.hasDomFixedHeader && liveInset(frame) && !nativeTint().blurred && nativeTint().r > .98f) break;
            if (i == 89) return fail("An opaque gradient did not extend the page canvas");
        }
        // The live compositor should keep moving between preview captures.
        const auto bands = dir / "bands.html";
        std::ofstream(bands) << R"HTML(<!doctype html><title>Bands</title>
            <style>
              body {margin:0;height:1800px;background:repeating-linear-gradient(#e32c20,#1256dc 80px,#e32c20 160px)}
              header {position:sticky;top:0;height:104px;box-sizing:border-box;border-bottom:1px solid silver}
            </style><body><span><header></header></span>)HTML";
        app.navigateActiveTab("file://" + bands.string());
        if (!until("Bands") || !originPainted(104)) return fail("Missing initial painted bands");
        app.executeActiveTabJs("scrollTo(0,200)");
        for (int i = 0; i < 30; ++i) draw();
        app.executeActiveTabJs(R"JS((()=>{
            let step = 0;
            function move() {
                scrollTo(0, 200 + 5 * (64 - Math.abs(++step - 64)));
                if (step < 128) requestAnimationFrame(move);
                else document.title = 'Returned';
            }
            requestAnimationFrame(move);
        })())JS");
        int moves = 0, between = 0;
        float lastY = -1;
        uint64_t lastRevision = 0;
        for (int i = 0; i < 500 && title() != "Returned"; ++i) {
            const auto frame = drawFrame();
            const auto& slot = app.activeWebSlotForTesting();
            if (!liveInset(frame) || !nativeTint().blurred)
                return fail("Scrolling bands lost their native backdrop");
            if (lastY >= 0 && lastY != slot.viewport.y) {
                ++moves;
                if (slot.frame.revision() == lastRevision) ++between;
            }
            lastY = slot.viewport.y;
            lastRevision = slot.frame.revision();
        }
        if (title() != "Returned" || moves < 10 || between < 5)
            return fail("Native scroll did not advance independently of snapshots");
        return 0;
    }

    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "restored-history") {
        // Save real Chromium visits, then replace the tab and reload the session from disk.
        const auto video = dir / "video.html", list = dir / "list.html";
        const std::string videoUrl = "file://" + video.string(), listUrl = "file://" + list.string();
        std::ofstream(video) << "<!doctype html><title>video</title><body style='height:100vh;background:linear-gradient(#111,#444)'>";
        std::ofstream(list) << "<!doctype html><title>list</title><body style='height:100vh;background:linear-gradient(white,#ccc)'>";
        auto& cache = app.browserProfile()->thumbnailCache;
        auto matches = [](const Image& image, int shade) {
            std::vector<uint8_t> row;
            return image.width() == 2400 && image.height() == 1496 && image.readTopRowsRGBA(13, row) &&
                   std::abs(int(row[(12 * 2400 + 20) * 4]) - shade) <= 5;
        };
        auto painted = [&](const char* page, int shade) {
            if (!until(page)) return false;
            for (int i = 0; i < 160; ++i) {
                draw();
                const auto& slot = app.activeWebSlotForTesting();
                if (slot.entryId && !slot.isLoading && isMeaningfulThumbnailFrame(slot.frame) && matches(slot.frame, shade))
                    return true;
            }
            return false;
        };
        auto reopen = [&](const std::string& otherUrl) {
            app.saveSession();
            // Another tab can overwrite the shared URL thumbnail with the wrong page.
            cache.put(otherUrl, app.activeWebSlotForTesting().frame, true);
            cache.clearMemory();
            if (!app.browserProfile()->tabGroups.load()) return false;
            app.openInitialTabs(true);
            return true;
        };
        app.settingsStore().data().restoreSessionOnLaunch = true;
        app.navigateActiveTab(listUrl);
        if (!painted("list", 255)) return fail("Missing original list frame");
        app.navigateActiveTab(videoUrl);
        if (!painted("video", 17) || !reopen(listUrl) || !painted("video", 17)) return fail("Video did not restore");
        std::ofstream(video) << "<!doctype html><title>pending video</title><body style='height:100vh'></body>";
        std::ofstream(list) << "<!doctype html><title>pending list</title><body style='height:100vh'></body>";
        for (int step = 0; step < 4; ++step) {
            const bool forward = step % 2;
            const int direction = forward ? -1 : 1;
            const int expected = forward ? (step == 1 ? 17 : 51) : (step == 0 ? 255 : 221);
            const auto& destination = forward ? videoUrl : listUrl;
            auto preview = [&](const DrawList& frame) {
                for (const auto& cmd : frame.images) {
                    if (cmd.style.layer == ImageLayer::Backdrop && cmd.frame.h >= 600 && cmd.frame.w >= 1199 &&
                        matches(cmd.image, expected)) return true;
                }
                return false;
            };
            for (bool cancel : {true, false}) {
                gesture(InputEvent::Scroll, ScrollPhase::Began, direction * 65);
                gesture(InputEvent::Scroll, ScrollPhase::Changed, direction * 600);
                if (!preview(drawFrame())) return fail("Restored swipe lacks the correct full-resolution visit during drag");
                gesture(InputEvent::Scroll, cancel ? ScrollPhase::Cancelled : ScrollPhase::Ended, 0);
                if (cancel && (!until(forward ? "list" : "video", 40) ||
                               app.activeWebSlotForTesting().url != (forward ? listUrl : videoUrl)))
                    return fail("Cancelled history swipe changed the restored page");
            }
            // Keep each destination blank through 1.2 seconds of animation time.
            int blank = 0, covered = 0;
            for (int i = 0; i < 190 && (blank < 6 || covered < 120); ++i) {
                const auto frame = drawFrame();
                const auto& slot = app.activeWebSlotForTesting();
                if (app.toolbar().tabs.at(app.toolbar().selected).address != destination) continue;
                if (frame.underlayPunchoutRect.w || !preview(frame) || std::abs(chrome.x - expected / 255.f) > .035f) {
                    std::cerr << "Restored history step " << step << " frame " << i
                              << " child width " << frame.underlayPunchoutRect.w << " tint " << chrome.x << '\n';
                    return fail("Restored swipe revealed the departing page or a blank surface after release");
                }
                ++covered;
                if (title() == (forward ? "pending video" : "pending list") && slot.frame &&
                    !isMeaningfulThumbnailFrame(slot.frame)) ++blank;
            }
            if (blank < 6 || covered < 120) return fail("Missing restored history blank paints");
            // Revisit with changed content. The reverse swipe must use this newer paint.
            app.executeActiveTabJs(forward
                ? "document.body.style.background='linear-gradient(#333,#555)';document.title='video'"
                : "document.body.style.background='linear-gradient(#ddd,#aaa)';document.title='list'");
            if (!painted(forward ? "video" : "list", forward ? 51 : 221))
                return fail("Restored swipe did not reveal the live page");
            std::cout << "Restored history step " << step << " held the correct 2400 px preview for "
                      << covered << " draws and revealed the live page\n" << std::flush;
            if (step == 2) {
                std::ofstream(list) << "<!doctype html><title>list</title><body style='height:100vh;background:linear-gradient(#ddd,#aaa)'>";
                if (!reopen(videoUrl) || !painted("list", 221)) return fail("List did not restore with forward history");
            }
        }
        return 0;
    }

    if (const auto* mode = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES"); mode && std::string_view(mode) == "history") {
        // History can commit while an SPA still paints the departing view. A
        // progress strip and an updated URL do not mean the destination is ready.
        const auto spa = dir / "history.html";
        std::ofstream(spa) << R"HTML(<!doctype html><title>list</title>
            <style>
                body { margin:0; height:100vh; background:repeating-linear-gradient(white 0 30px, #ccc 30px 44px) }
                .detail { background:linear-gradient(110deg,#fff,#eee) }
                .loading::before { content:""; position:fixed; inset:0 0 auto; height:3px; background:#2684ff }
            </style>
            <body class="loading"><script>
            addEventListener('popstate', () => {
                const back = !location.hash;
                document.title = 'pending';
                document.body.classList.add('loading');
                setTimeout(() => {
                    document.body.className = back ? '' : 'detail';
                    document.title = back ? 'list' : 'detail';
                }, 1100);
            });
            </script>)HTML";
        app.navigateActiveTab("file://" + spa.string());
        if (!until("list")) return fail("List did not load");
        // The native child can report its new title before its first capture.
        int neutralFrames = 0;
        for (int i = 0; i < 180 && neutralFrames < 8; ++i) {
            draw();
            neutralFrames = chrome.x > .9f && chrome.y > .9f && chrome.z > .9f ? neutralFrames + 1 : 0;
        }
        if (neutralFrames < 8) {
            std::cerr << "List tint " << chrome.x << " " << chrome.y << " " << chrome.z << '\n';
            return fail("A thin progress strip tinted the toolbar");
        }
        // Chromium can skip script-created entries without user activation.
        auto activate = InputEvent::signal(InputEvent::MouseDown);
        activate.x = activate.y = 300;
        app.onInput(activate);
        activate.type = InputEvent::MouseUp;
        app.onInput(activate);
        app.executeActiveTabJs(R"JS(
            history.pushState({}, '', '#detail');
            document.body.className = 'detail';
            document.title = 'detail';
        )JS");
        if (!until("detail")) return fail("Detail view did not load");
        for (int i = 0; i < 35; ++i) draw();
        for (int direction : {1, -1}) {
            // At the top edge, initial finger drift must not start a pull
            // before the slanted Back or Forward gesture becomes clear.
            gesture(InputEvent::Scroll, ScrollPhase::Began, direction, 3);
            gesture(InputEvent::Scroll, ScrollPhase::Changed, direction * 5, -1);
            gesture(InputEvent::Scroll, ScrollPhase::Changed, direction * 15, 10);
            gesture(InputEvent::Scroll, ScrollPhase::Changed, direction * 650);
            gesture(InputEvent::Scroll, ScrollPhase::Ended, 0);
            bool pending = false, revealed = false;
            int updatedFrames = 0;
            for (int i = 0; i < 300; ++i) {
                const auto live = draw().w > 0;
                if (title() == "pending") {
                    pending = true;
                    if (live) return fail("Swipe exposed departing content after the SPA history commit");
                } else if (pending && title() == (direction > 0 ? "list" : "detail")) {
                    if (live) {
                        revealed = true;
                        break;
                    }
                    if (++updatedFrames > 40) return fail("Swipe kept the snapshot over an updated SPA view");
                }
            }
            if (!pending || !revealed) {
                std::cerr << "Direction " << direction << " saw pending " << pending << " title " << title()
                          << " URL " << app.toolbar().tabs.at(app.toolbar().selected).address << '\n';
                return fail("Swipe did not hand off to the updated SPA view");
            }
        }
        // Traverse more pages than the decoded cache can retain. Both
        // directions must recover the original capture at display resolution.
        auto pageName = [](int n) { return "viewport-" + std::to_string(n); };
        auto settled = [&](int n) {
            if (!until(pageName(n).c_str())) return false;
            for (int i = 0; i < 90; ++i) {
                draw();
                const auto& slot = app.activeWebSlotForTesting();
                if (!slot.reloadHold && slot.entryId && slot.frame.width() == 2400 &&
                    slot.frame.height() >= 1496 && i >= 12) return true;
            }
            return false;
        };
        for (int i = 0; i < 6; ++i) {
            auto path = dir / (pageName(i) + ".html");
            std::ofstream(path) << "<!doctype html><title>" << pageName(i)
                << "</title><style>body{margin:0;height:2200px;background:linear-gradient(90deg,rgb("
                << (25 + i * 38) << ",60,90),#00f)}</style>";
            app.navigateActiveTab("file://" + path.string());
            if (!settled(i)) return fail("Full-size navigation fixture did not settle");
        }
        int current = 5;
        for (int sign : {1, -1}) {
            for (int i = 0; i < 5; ++i) {
                current -= sign;
                gesture(InputEvent::Scroll, ScrollPhase::Began, sign * 65);
                gesture(InputEvent::Scroll, ScrollPhase::Changed, sign * 640);
                const auto drag = drawFrame();
                bool found = false;
                for (const auto& cmd : drag.images) {
                    if (cmd.style.layer != ImageLayer::Backdrop || cmd.frame.h < 600 || cmd.frame.w < 1199) continue;
                    if (cmd.image.width() < 2400 || cmd.image.height() < 1496 ||
                        cmd.frame.w * 2 > cmd.image.width() + .01f || cmd.frame.h * 2 > cmd.image.height() + .01f)
                        return fail("History gesture enlarged a reduced-resolution capture");
                    if (std::abs(cmd.frame.x * 2 - std::round(cmd.frame.x * 2)) > .001f)
                        return fail("History preview moved by fractional device pixels");
                    // The corner includes Chromium's inset edge shading.
                    // Sample the gradient ten points into the document.
                    std::vector<uint8_t> row;
                    if (cmd.image.height() == 1496 && cmd.image.readTopRowsRGBA(13, row) &&
                        std::abs(int(row[(12 * cmd.image.width() + 20) * 4]) - (25 + current * 38)) < 10)
                        found = true;
                }
                if (!found) {
                    std::cerr << "Missing original capture for " << pageName(current) << '\n';
                    return fail("Back or Forward showed the wrong entry or no preview");
                }
                gesture(InputEvent::Scroll, ScrollPhase::Ended, 0);
                if (!settled(current)) return fail("History traversal did not restore the live page");
            }
        }
        return 0;
    }

    // A translation glyph remains on screen while language detection is
    // reset. Check both its fade and a window losing focus mid-transition.
    {
        BrowserToolbar bar;
        bar.tabs.assign(6, {"Site", "https://wikiversity.org/"});
        bar.selected = 5;
        ElementContext context{};
        context.vpH = 800;
        bool checked = false;
        for (int width : {950, 1100, 1200, 1450}) {
            context.vpW = width;
            bar.layout(width, 800);
            for (bool enabled : {true, false}) {
                bar.setTranslateState(enabled, false);
                for (int i = 0; i < 18; ++i) {
                    context.windowActive = (i % 2) == 0;
                    bar.pageLoading = i < 6;
                    bar.tick(.016f);
                    DrawList frame;
                    bar.draw(context, frame, renderer);
                    float x = 0, end = 0;
                    bool full = false;
                    for (const auto& text : frame.texts) {
                        if (text.text == "sf:translate") x = text.x;
                        if (text.text.starts_with("wiki")) {
                            end = text.x + renderer.measureTextWidth(text.text, 13, FontWeight::Regular);
                            full = text.text == "wikiversity.org";
                        }
                    }
                    if (!x || !end) continue;
                    checked = true;
                    if (end > x - 13.f) return fail("Domain overlapped the translation icon during navigation");
                    if (bar.tabRect(5).w >= 210 && !full) return fail("Domain truncated despite available space");
                }
            }
        }
        if (!checked) return fail("Missing compact translation fixture");
    }

    for (auto name : {"previous", "loading"}) {
        auto file = dir / (std::string(name) + ".html");
        std::ofstream(file) << "<!doctype html><title>" << name << "</title>"
            "<style>body{margin:0;height:3000px;background:linear-gradient(red,blue)}</style>"
            "<script>addEventListener('wheel',()=>window.sawWheel=true,{passive:true})</script>";
        app.navigateActiveTab("file://" + file.string());
        if (!until(name)) return fail("Missing native page");
    }
    app.executeActiveTabJs(R"JS(
        scrollTo(0,400);
        document.body.innerText = 'New job output';
        document.title = 'running';
        const initialWidth = innerWidth, initialHeight = innerHeight;
        addEventListener('resize', () => {
            if (innerWidth !== initialWidth || innerHeight !== initialHeight) document.title = 'reflow';
        });
    )JS");
    if (!until("running")) return fail("Live update missing");
    auto drag = gesture(InputEvent::Scroll, ScrollPhase::Began, 140);
    if (drag.x < 100 || drag.w < 950 || drag.right() != 1200)
        return fail("Back drag replaced live content with a stale preview");
    gesture(InputEvent::Scroll, ScrollPhase::Cancelled, 0);
    for (int i = 0; i < 30; ++i) draw();
    if (!until("running")) return fail("Cancelled drag did not restore the live page");

    // Reverse a small positive pinch through 1x, then let the spring return.
    gesture(InputEvent::Magnify, ScrollPhase::Began, 0);
    gesture(InputEvent::Magnify, ScrollPhase::Changed, .01f);
    float preceding = 1200.f;
    for (int i = 0; i < 5; ++i) {
        const auto rect = gesture(InputEvent::Magnify, ScrollPhase::Changed, -.07f);
        if (rect.w >= preceding || rect.w < preceding - 50.f)
            return fail("Overshoot paused or jumped at the native zoom boundary");
        preceding = rect.w;
    }
    for (int i = 0; i < 15; ++i) draw();
    const auto small = draw();
    if (small.w <= 0 || small.w > 1150 || small.x <= 0) return fail("Did not enter pinch overshoot");
    gesture(InputEvent::Magnify, ScrollPhase::Ended, 0);
    for (int i = 0; i < 100; ++i) draw();
    if (title() != "running" || draw().w != 1200) return fail("Elastic zoom resized the layout viewport");
    app.executeActiveTabJs("document.title = Math.abs(scrollY - 400) <= 1 ? 'stable' : 'shifted ' + scrollY;");
    if (!until("stable")) return fail("Elastic zoom shifted the page");

    // Hold a scrolled opener in the background until only its thumbnail
    // remains. The close gesture must bridge to a full-size, live child.
    const auto child = dir / "child.html";
    std::ofstream(child) << R"HTML(<!doctype html><title>child</title>
        <style>body{margin:0;height:4000px;background:linear-gradient(90deg,#13f,#fa1)}</style>)HTML";
    app.openBackgroundTab("file://" + child.string());
    for (int i = 0; i < 240 && !app.hasTabThumbnail(1); ++i) draw();
    if (!app.hasTabThumbnail(1)) return fail("No background thumbnail");
    app.selectTab(1);
    if (!until("child")) return fail("Background tab did not activate");
    auto waitScale = [&](float low, float high) {
        for (int i = 0; i < 120; ++i) {
            draw();
            const auto& slot = app.activeWebSlotForTesting();
            if (!slot.metricsRequestInFlight &&
                slot.viewport.hasInnerMetrics && slot.viewportScale >= low && slot.viewportScale <= high &&
                slot.frame.width() == 2400 && !slot.viewport.pinching) return true;
        }
        const auto& slot = app.activeWebSlotForTesting();
        std::cerr << "Scale " << slot.viewportScale << " inFlight " << slot.metricsRequestInFlight
                  << " inner " << slot.viewport.hasInnerMetrics << " pinching " << slot.viewport.pinching
                  << " frame " << slot.frame.width() << '\n';
        return false;
    };
    if (!waitScale(1, 1)) return fail("Activated thumbnail did not recover full resolution");
    // A warm switch must expose the selected native child on the first
    // frame, even when no new screenshot has arrived from the renderer.
    for (int i = 0; i < 6; ++i) {
        app.selectTab(i % 2);
        DrawList first;
        app.buildDrawList(first, renderer);
        if (first.underlayPunchoutRect.w != 1200 || app.activeWebSlotForTesting().reloadHoldFrame)
            return fail("Warm tab switch replaced the live child with a preview");
        if (!until(i % 2 ? "child" : "stable")) return fail("Wrong page after tab switch");
    }
    if (!waitScale(1, 1)) return fail("Tab cycling lost full resolution");
    // The renderer can keep sending scroll metrics at the old scale. The
    // browser still zooms the live child. Neither history nor overview owns
    // the next two-finger gesture until the child really returns to 1x.
    app.executeActiveTabJs(R"JS(
        window.viewportDescriptor = Object.getOwnPropertyDescriptor(window, 'visualViewport');
        window.realViewport = window.visualViewport;
        Object.defineProperty(window, 'visualViewport', {
            configurable: true, value: {scale:1, offsetLeft:0, offsetTop:0}
        });
        document.title='delayed';
    )JS");
    if (!until("delayed")) return fail("Could not delay viewport reports");
    gesture(InputEvent::Magnify, ScrollPhase::Began, .25f);
    for (int i = 0; i < 3; ++i) gesture(InputEvent::Magnify, ScrollPhase::Changed, .25f);
    gesture(InputEvent::Magnify, ScrollPhase::Ended, 0);
    for (int i = 0; i < 25; ++i) draw();
    app.executeActiveTabJs("document.title=realViewport.scale>2.3 ? 'zoomed' : 'scale '+realViewport.scale");
    if (!until("zoomed")) return fail("Live child did not zoom");
    if (!waitScale(2.3f, 2.6f)) return fail("Stale viewport hid live child zoom");
    app.executeActiveTabJs("window.panStart=[realViewport.pageLeft,realViewport.pageTop]");
    if (gesture(InputEvent::Scroll, ScrollPhase::Began, 160).w != 1200)
        return fail("Pan with delayed telemetry started history");
    gesture(InputEvent::Scroll, ScrollPhase::Changed, 50);
    gesture(InputEvent::Scroll, ScrollPhase::Ended, 0);
    gesture(InputEvent::Scroll, ScrollPhase::Began, 0, -120);
    gesture(InputEvent::Scroll, ScrollPhase::Changed, 0, -60);
    gesture(InputEvent::Scroll, ScrollPhase::Ended, 0);
    for (int i = 0; i < 15; ++i) draw();
    app.executeActiveTabJs(R"JS(
        document.title = realViewport.pageLeft < panStart[0]-5 && realViewport.pageTop > panStart[1]+5
            ? 'panned' : JSON.stringify([panStart, realViewport.pageLeft, realViewport.pageTop]);
    )JS");
    if (!until("panned")) return fail("Zoomed viewport did not pan on both axes");
    gesture(InputEvent::Magnify, ScrollPhase::Began, 0);
    if (gesture(InputEvent::Magnify, ScrollPhase::Changed, -.1f).w != 1200)
        return fail("A zoomed page entered overview");
    gesture(InputEvent::Magnify, ScrollPhase::Ended, 0);
    if (!waitScale(2.1f, 2.3f)) return fail("Second pinch did not reduce live zoom");
    gesture(InputEvent::Magnify, ScrollPhase::Began, -.5f);
    gesture(InputEvent::Magnify, ScrollPhase::Changed, -.25f);
    gesture(InputEvent::Magnify, ScrollPhase::Ended, 0);
    if (!waitScale(1, 1)) return fail("Could not zoom back out with delayed telemetry");

    // A zoom can also originate in Chromium, without native pinch deltas.
    // First contact has to recover the correct scale before swipe routing.
    auto contacts = [&](int count) {
        auto e = InputEvent::signal(InputEvent::GestureContacts);
        e.x = 630; e.y = 590; e.precise = true;
        e.contactSource = GestureContactSource::PhysicalIndirect;
        e.contactCount = count;
        e.phase = count ? ScrollPhase::Began : ScrollPhase::Ended;
        app.onInput(e);
    };
    app.activeWebSlotForTesting().tab->setPageScale(2.5f);
    for (int i = 0; i < 12; ++i) draw();
    contacts(2);
    if (!waitScale(2.49f, 2.51f)) return fail("First contact missed external zoom");
    if (draw().w != 1200) return fail("External zoom retained the previous pinch spring");
    if (gesture(InputEvent::Scroll, ScrollPhase::Began, 190).w != 1200)
        return fail("External zoom started history");
    gesture(InputEvent::Scroll, ScrollPhase::Ended, 0);
    contacts(0);
    app.activeWebSlotForTesting().tab->setPageScale(1);
    for (int i = 0; i < 12; ++i) draw();
    contacts(2);
    if (!waitScale(1, 1)) {
        app.executeActiveTabJs("document.title='actual '+realViewport.scale");
        for (int i = 0; i < 10; ++i) draw();
        std::cerr << title() << '\n';
        return fail("First contact missed external reset");
    }
    contacts(0);
    app.executeActiveTabJs(R"JS(
        if (viewportDescriptor) Object.defineProperty(window, 'visualViewport', viewportDescriptor);
        else delete window.visualViewport;
        document.title = visualViewport.scale===1 ? 'child' : 'still zoomed';
    )JS");
    if (!until("child")) return fail("Live child remained magnified");
    gesture(InputEvent::Magnify, ScrollPhase::Began, .12f);
    gesture(InputEvent::Magnify, ScrollPhase::Ended, 0);
    if (!waitScale(1.09f, 1.15f)) return fail("Single-sample native pinch lost its zoom");
    gesture(InputEvent::Scroll, ScrollPhase::Began, 0, 400);
    gesture(InputEvent::Scroll, ScrollPhase::Changed, 0, 300);
    gesture(InputEvent::Scroll, ScrollPhase::Ended, 0);
    if (draw().w != 1200 || app.isActiveWebLoading()) return fail("Zoomed pan started pull-to-refresh");
    gesture(InputEvent::Scroll, ScrollPhase::Began, 220);
    if (draw().w != 1200) return fail("Zoomed horizontal pan started a history swipe");
    gesture(InputEvent::Scroll, ScrollPhase::Ended, 0);
    gesture(InputEvent::Magnify, ScrollPhase::Began, 0);
    gesture(InputEvent::Magnify, ScrollPhase::Changed, -.21f);
    gesture(InputEvent::Magnify, ScrollPhase::Ended, 0);
    if (!waitScale(1, 1) || !until("child")) return fail("Pinch did not return to 1x");
    app.executeActiveTabJs("document.title=(innerWidth===1200 && visualViewport.scale===1) ? 'sized' : 'shrunk'");
    if (!until("sized")) return fail("Thumbnail capture or pinch changed the layout viewport");
    gesture(InputEvent::Scroll, ScrollPhase::Began, 80);
    gesture(InputEvent::Scroll, ScrollPhase::Changed, 650);
    for (int i = 0; i < 8; ++i) {
        const auto preview = drawFrame();
        // Metal can composite both pages in one frame, with a native child
        // fallback when the outgoing capture is unavailable. Check each side.
        const auto hole = preview.underlayPunchoutRect;
        bool childVisible = hole.x >= 600 && hole.w > 0 && hole.right() == 1200;
        bool openerVisible = false;
        for (const auto& cmd : preview.images) {
            if (cmd.style.layer != ImageLayer::Backdrop || cmd.frame.h < 600 || cmd.frame.w < 1199) continue;
            if (cmd.image.width() != 2400 || cmd.image.height() < 1496 || !isMeaningfulThumbnailFrame(cmd.image))
                return fail("Swipe used a blank or reduced-resolution page");
            if (cmd.frame.x < 0 && cmd.style.clipRect.x == 0 && cmd.style.clipRect.z > 500)
                openerVisible = true;
            if (cmd.frame.x >= 600 && cmd.style.clipRect.x == cmd.frame.x &&
                cmd.style.clipRect.z > 0 && cmd.style.clipRect.x + cmd.style.clipRect.z == 1200)
                childVisible = true;
        }
        if (!openerVisible || !childVisible) return fail("Swipe lost the opener or the moving child");
    }
    gesture(InputEvent::Scroll, ScrollPhase::Ended, 0);
    bool sawCover = false, resumed = false;
    for (int i = 0; i < 150; ++i) {
        const auto frame = drawFrame();
        if (app.toolbar().tabs.size() != 1) continue;
        if (frame.underlayPunchoutRect.w > 0) {
            if (!sawCover || frame.underlayPunchoutRect.w != 1200) return fail("Premature opener reveal");
            resumed = true;
            break;
        }
        if (std::none_of(frame.images.begin(), frame.images.end(), [](const auto& cmd) {
            return cmd.style.layer == ImageLayer::Backdrop && cmd.frame.w >= 1199 &&
                cmd.frame.h > 600 && cmd.image.width() == 2400 && isMeaningfulThumbnailFrame(cmd.image);
        })) return fail("Opener cover lost the display-resolution swipe image");
        sawCover = true;
    }
    if (!resumed || !until("stable")) return fail("Opener stayed covered after the child closed");
    gesture(InputEvent::Scroll, ScrollPhase::MomentumBegan, 40, -90);
    gesture(InputEvent::Scroll, ScrollPhase::MomentumChanged, 20, -50);
    gesture(InputEvent::Scroll, ScrollPhase::MomentumEnded, 0);
    gesture(InputEvent::Scroll, ScrollPhase::Began, 0, 36);
    gesture(InputEvent::Scroll, ScrollPhase::Changed, 0, 36);
    gesture(InputEvent::Scroll, ScrollPhase::Ended, 0);
    for (int i = 0; i < 20; ++i) draw();
    app.executeActiveTabJs("document.title = scrollY > 300 && scrollY < 395 ? 'resumed' : 'offset ' + scrollY");
    if (!until("resumed")) return fail("The first scroll after returning used the child position");
    // Closing a normal blank tab has no swipe callback to provide a cover.
    app.toolbar().newTab();
    if (app.toolbar().tabs.size() != 2) return fail("New Tab did not open");
    for (int i = 0; i < 15; ++i) draw();
    app.closeTab(1);
    DrawList firstReturn;
    app.buildDrawList(firstReturn, renderer);
    if (firstReturn.underlayPunchoutRect.w || std::none_of(firstReturn.images.begin(), firstReturn.images.end(),
        [](const auto& cmd) {
            return cmd.style.layer == ImageLayer::Backdrop && cmd.frame.w >= 1199 &&
                cmd.frame.h > 600 && isMeaningfulThumbnailFrame(cmd.image);
        })) return fail("Closing a blank tab did not cover the first frame");
    if (!waitScale(1, 1) || draw().w != 1200 || !until("resumed"))
        return fail("Closing a blank tab did not restore the full-size document");
    app.navigateActiveTab("safarium://start");
    for (int i = 0; i < 12; ++i) draw();
    const auto startStyle = drawFrame().backdrop.style;
    for (bool cancel : {true, false}) {
        gesture(InputEvent::Scroll, ScrollPhase::Began, 48);
        gesture(InputEvent::Scroll, ScrollPhase::Changed, 610);
        const auto dragging = drawFrame();
        if (dragging.backdrop.style != startStyle || dragging.underlayPunchoutRect.w)
            return fail("Back from Start Page switched the window backdrop mid-gesture");
        gesture(InputEvent::Scroll, cancel ? ScrollPhase::Cancelled : ScrollPhase::Ended, 0);
        if (cancel) {
            for (int i = 0; i < 24; ++i)
                if (drawFrame().backdrop.style != startStyle) return fail("Cancelled Start Page gesture flashed");
            if (!app.toolbar().tabs.at(0).address.empty()) return fail("Cancelled swipe left the Start Page");
        }
    }
    if (!until("resumed")) return fail("Start Page did not return to the live document");

    // Reuse a tab with an unrelated document still hidden under Start.
    // The old document must never be exposed while the next one is blank.
    const auto delayed = dir / "shell-return.html";
    std::ofstream(delayed) << "<!doctype html><title>blank target</title><body></body>";
    app.navigateActiveTab("safarium://start");
    for (int i = 0; i < 8; ++i) draw();
    app.navigateActiveTab("file://" + delayed.string());
    int emptyPaints = 0;
    for (int i = 0; i < 120 && emptyPaints < 6; ++i) {
        const auto frame = drawFrame();
        const auto& slot = app.activeWebSlotForTesting();
        if (frame.underlayPunchoutRect.w || frame.backdrop.style != startStyle ||
            std::any_of(frame.images.begin(), frame.images.end(), [](const auto& cmd) {
                return cmd.style.layer == ImageLayer::Backdrop && cmd.image.width() == 2400 && cmd.frame.h > 600;
            })) return fail("Start Page exposed the unrelated hidden document");
        if (title() == "blank target" && slot.frame && !isMeaningfulThumbnailFrame(slot.frame)) ++emptyPaints;
    }
    if (emptyPaints < 6) return fail("Missing blank paints behind Start Page");
    app.executeActiveTabJs("document.body.style.cssText='height:3000px;background:linear-gradient(red,blue)';document.title='fresh'");
    if (!until("fresh", 110)) return fail("Start Page failed to hand off to the painted document");

    // A loading screen can disappear without a viewport or navigation event.
    app.executeActiveTabJs("scrollTo(0,0); document.body.style.background='linear-gradient(lime,green)';");
    for (int i = 0; i < 60; ++i) draw();
    if (chrome.y < .7f) return fail("Missing loading screen tint");
    app.executeActiveTabJs("document.body.style.background='linear-gradient(blue,navy)';");
    // Core Animation now interpolates the native tint. Inspect the color
    // animation on that layer, since Metal never draws the intermediate colors.
    bool animating = false;
    for (int i = 0; i < 120; ++i) {
        draw();
        const auto tint = nativeTint();
        animating |= tint.animating && tint.b > .7f && tint.g < .2f;
        if (animating) break;
    }
    if (!animating || chrome.z < .7f || chrome.y > .2f) {
        std::cerr << "Toolbar tint " << chrome.x << " " << chrome.y << " " << chrome.z
                  << " animated " << animating << '\n';
        return fail("Toolbar did not fade away from the loading screen tint");
    }

    // A trailing-only snapshot would leave the toolbar unchanged until the
    // animation ended. Confirm both colors appear while still in motion.
    app.executeActiveTabJs(R"JS(
        document.body.style.background = 'repeating-linear-gradient(red 0 350px, blue 350px 700px)';
        document.title = 'scrolling';
        let position = 0;
        function move() {
            scrollTo(0, position);
            position += 14;
            if (position < 2000) requestAnimationFrame(move);
            else document.title = 'done';
        }
        requestAnimationFrame(move);
    )JS");
    if (!until("scrolling")) return fail("Scroll fixture did not start");
    int last = 0, changes = 0;
    for (int i = 0; i < 600 && title() == "scrolling"; ++i) {
        draw();
        if (!liveInset(drawFrame())) return fail("Running animation lost the native inset");
        const auto document = compositor();
        if (!document || document.height() != 1600) return fail("Missing animated compositor frame");
        const auto pixels = document.pixels();
        const auto at = (48 * document.width() + document.width() / 2) * 4;
        const int color = pixels[at] > pixels[at + 2] + 100 ? 1 : pixels[at + 2] > pixels[at] + 100 ? 2 : 0;
        if (!color) continue;
        if (last && color != last) ++changes;
        last = color;
    }
    if (title() != "done" || changes < 3) {
        std::cerr << "Toolbar transitions " << changes << ", page state " << title() << '\n';
        return fail("Toolbar stopped repainting during scroll");
    }
    // A fixed dark header over a white canvas can produce a transient
    // canvas-colored capture when the native child moves down at the edge.
    app.executeActiveTabJs(R"JS(
        scrollTo(0, 0);
        document.body.style.background = 'white';
        document.body.innerHTML = '<header style="position:fixed;inset:0 0 auto;height:60px;background:#111"></header>';
        document.title = 'edge';
    )JS");
    if (!until("edge")) return fail("Missing overscroll fixture");
    for (int i = 0; i < 125 && std::max(chrome.x,chrome.z) > .09f; ++i) draw();
    if (chrome.x > .09f || chrome.z > .09f) return fail("Missing dark header before overscroll");
    gesture(InputEvent::Scroll, ScrollPhase::Began, 0, 2);
    if (gesture(InputEvent::Scroll, ScrollPhase::Changed, 0, 40).y < 70)
        return fail("Small vertical start failed to reach pull-to-refresh");
    app.executeActiveTabJs("document.querySelector('header').style.top = '26px'; document.body.style.background = '#fafafa'");
    for (int i = 0; i < 25; ++i) {
        draw();
        if (chrome.x > .1f || chrome.z > .1f) return fail("Canvas replaced the toolbar during overscroll");
    }
    app.executeActiveTabJs("document.querySelector('header').style.top = '0'");
    gesture(InputEvent::Scroll, ScrollPhase::Ended, 0);
    for (int i = 0; i < 60; ++i) {
        draw();
        if (chrome.x > .1f || chrome.z > .1f) return fail("Toolbar flashed during overscroll return");
    }
    app.executeActiveTabJs("document.querySelector('header').style.background = '#eee'; document.body.style.background = 'linear-gradient(#eee,white)'");
    for (int i = 0; i < 100 && chrome.x < .85f; ++i) draw();
    if (chrome.x < .85f) return fail("Toolbar stopped updating after overscroll");
    DragData data;
    data.isFile = true;
    data.filePaths = {(dir / "previous.html").string()};
    DragEvent event{};
    event.x = 520;
    event.y = 320;
    const auto count = app.toolbar().tabs.size();
    if (!app.onDragEntered(event, data) || !app.onDragPerformed(event, data) ||
        !until("previous") || app.toolbar().tabs.size() != count)
        return fail("Native page swallowed a file or opened it in a new tab");

    // Start scrolling before the reload commits. The first moving frame and
    // every frame through commit must show the live child, even if CEF has
    // not supplied a new snapshot yet.
    for (int i = 0; i < 20; ++i) draw();
    auto reload = InputEvent::signal(InputEvent::KeyDown);
    reload.cmd = true;
    reload.ch = 'r';
    app.onInput(reload);
    DrawList covered;
    app.buildDrawList(covered, renderer);
    if (covered.underlayPunchoutRect.w) return fail("Missing reload cover before scrolling");
    if (gesture(InputEvent::Scroll, ScrollPhase::Began, 0, -24).w != 1200)
        return fail("Reload cover obscured the first scroll delta");
    for (int i = 0; i < 24; ++i) {
        if (gesture(InputEvent::Scroll, ScrollPhase::Changed, 0, -12).w != 1200)
            return fail("Reload restored a stale snapshot during scrolling");
    }
    gesture(InputEvent::Scroll, ScrollPhase::Ended, 0);
    if (!until("previous")) return fail("Scrolled reload did not finish");
    // Restoring the previous document's offset alone can also yield a positive scrollY.
    app.executeActiveTabJs("requestAnimationFrame(() => document.title = window.sawWheel && scrollY > 0 ? 'moved' : 'stuck')");
    if (!until("moved")) return fail("Renderer lost scroll input across reload");

    // A typed URL or favorite can replace the native child before OnLoadStart.
    // Keep the next document empty until we have seen its blank snapshot.
    const auto emptyPage = dir / "delayed-paint.html";
    std::ofstream(emptyPage) << "<!doctype html><title>empty</title><body></body>";
    app.toolbar().focusAddress();
    for (int i = 0; i < 15; ++i) draw();
    app.navigateActiveTab("file://" + emptyPage.string());
    DrawList departing;
    app.buildDrawList(departing, renderer);
    if (departing.underlayPunchoutRect.w) return fail("Navigation exposed the child before commit");
    int blankFrames = 0;
    for (int i = 0; i < 150 && blankFrames < 5; ++i) {
        const auto frame = drawFrame();
        const auto& slot = app.activeWebSlotForTesting();
        const bool covered = std::any_of(frame.images.begin(), frame.images.end(), [](const auto& img) {
            return img.style.layer == ImageLayer::Backdrop && img.frame.w == 1200 &&
                img.frame.h > 600 && isMeaningfulThumbnailFrame(img.image);
        });
        if (frame.underlayPunchoutRect.w || !covered)
            return fail("Navigation flashed a blank frame before the first paint");
        if (title() == "empty" && slot.frame && !isMeaningfulThumbnailFrame(slot.frame)) ++blankFrames;
    }
    if (blankFrames < 5) return fail("Missing blank destination snapshot");
    app.executeActiveTabJs("document.body.style.background='linear-gradient(90deg,green,yellow)'; document.title='painted'");
    if (!until("painted", 80)) return fail("Navigation did not reveal the painted destination");
    app.navigateActiveTab("file://" + emptyPage.string() + "#anchor");
    for (int i = 0; i < 10; ++i) {
        if (!draw().w) return fail("Navigation covered a same-page anchor change");
    }

    app.navigateActiveTab("file://" + (dir / "previous.html").string());
    auto pinch = InputEvent::signal(InputEvent::Magnify);
    pinch.x = 630; pinch.y = 590; pinch.precise = true;
    pinch.phase = ScrollPhase::Began;
    app.onInput(pinch);
    pinch.phase = ScrollPhase::Changed;
    pinch.magnification = .08f;
    app.onInput(pinch);
    DrawList zooming;
    app.buildDrawList(zooming, renderer);
    if (!zooming.underlayPunchoutRect.w) return fail("Navigation obscured pinch input");
    gesture(InputEvent::Magnify, ScrollPhase::Ended, 0);
    if (!until("previous")) return fail("Pinched navigation did not finish");

    // A native search field can change while the toolbar snapshot stays idle.
    // Submit with Return before another screenshot can replace the old query.
    const auto search = dir / "search.html";
    std::ofstream(search) << R"HTML(<!doctype html><title>search</title>
        <style>body{height:100vh;background:linear-gradient(red,blue)}</style>
        <form><input type="search" name="q" value="test"></form>
        <script>
            const field = document.querySelector('input');
            if (location.search) {
                document.title = field.value = new URLSearchParams(location.search).get('q');
                field.form.onsubmit = event => {
                    event.preventDefault();
                    field.blur();
                    location.search = new URLSearchParams({q: field.value});
                };
            }
        </script>
    )HTML";
    app.navigateActiveTab("file://" + search.string());
    if (!until("search")) return fail("Missing search fixture");
    // First submit a normal GET, then a scripted search that blurs before navigating.
    for (const std::string query : {"test 2", "test 3"}) {
        const auto& slot = app.activeWebSlotForTesting();
        app.executeActiveTabJs("document.querySelector('input').focus()");
        for (int i = 0; i < 100 && !slot.tab->isEditableFocused(); ++i) draw();
        if (!slot.tab->isEditableFocused()) return fail("Missing focused search field");
        if (!compositor() || !isMeaningfulThumbnailFrame(slot.frame)) return fail("Missing initial search snapshot");
        const auto edited = std::chrono::steady_clock::now();
        app.executeActiveTabJs("document.querySelector('input').value = '" + query + "'");
        slot.tab->sendKeyEvent(13, '\r', true, 0, 36);
        slot.tab->sendCharEvent('\r', 0);
        slot.tab->sendKeyEvent(13, '\r', false, 0, 36);
        bool submitted = false;
        for (int i = 0; i < 200; ++i) {
            const auto live = draw().w == 1200;
            if (const auto cover = slot.reloadHoldFrame.nativeSurface();
                cover && macCaptureViewport(*cover).requestedAt < edited)
                return fail("Return restored a snapshot from before the search edit");
            if (live && !slot.isLoading && title() == query) {
                submitted = true;
                break;
            }
        }
        if (!submitted) return fail("Return did not submit the edited query");
    }
    return 0;
}

static int exerciseOverviewInterruptions(SafariumApp& app, Renderer& renderer) {
    auto fail = [](const char* message) { std::cerr << "Overview interruption: " << message << '\n'; return 1; };
    auto& bar = app.toolbar();
    const int history = bar.selected;
    app.openBackgroundTab("safarium://start");
    const int home = history + 1;
    if (home >= int(bar.tabs.size()) || !bar.tabs[home].address.empty()) return fail("Missing Start Page");
    auto frame = [&](float dt = 0) {
        for (; dt > 0; dt -= 1.f / 60) app.tick(std::min(dt, 1.f / 60));
        DrawList result;
        app.buildDrawList(result, renderer);
        return result;
    };
    struct Heading { float x, y, scale; };
    auto heading = [](const DrawList& dl) {
        for (const auto& t : dl.texts)
            if (t.text == "History" && t.sizePt > 20) return Heading{t.x, t.y, t.drawScale};
        return Heading{};
    };
    enum Interrupt { resize, reduce, resizeHeld, reopen, regrab };
    for (bool pinch : {false, true}) for (auto action : {resize, reduce, resizeHeld, reopen, regrab}) {
        if (!pinch && action == resizeHeld) continue;
        app.setReducedMotion(false);
        app.setViewport(1200, 800);
        app.selectTab(home);
        app.setTabOverviewOpen(true, true);
        const auto card = heading(frame(.3f));
        if (card.scale <= 0 || card.scale >= 1) return fail("Could not locate the History card");
        auto send = [&](InputEvent::Type type, ScrollPhase phase = ScrollPhase::Unspecified, float mag = 0) {
            auto event = InputEvent::signal(type);
            event.x = card.x + 48;
            event.y = card.y + 36;
            event.phase = phase;
            event.magnification = mag;
            event.precise = true;
            app.onInput(event);
        };
        if (pinch) {
            send(InputEvent::Magnify, ScrollPhase::Began);
            send(InputEvent::Magnify, ScrollPhase::Changed, .02f);
            send(InputEvent::Magnify, ScrollPhase::Changed, .40f);
            if (action == resizeHeld) {
                const auto held = heading(frame());
                app.setViewport(1080, 720);
                const auto resized = heading(frame());
                send(InputEvent::Magnify, ScrollPhase::Changed, 0);
                const auto resumed = heading(frame());
                if (held.scale <= card.scale || std::abs(held.scale - resized.scale) > .06f ||
                    std::abs(resized.x - resumed.x) > .1f || std::abs(resized.scale - resumed.scale) > .001f)
                    return fail("A held pinch snapped to the grid or resumed from stale window bounds");
            }
            send(InputEvent::Magnify, ScrollPhase::Changed, .35f);
            send(InputEvent::Magnify, ScrollPhase::Ended);
        } else {
            send(InputEvent::MouseDown);
            send(InputEvent::MouseUp);
        }
        frame(.035f);
        if (app.isTabOverviewOpen()) return fail("History card did not begin expanding");
        if (action == resize) app.setViewport(1080, 720);
        if (action == reduce) app.setReducedMotion(true);
        if (action == reopen) app.setTabOverviewOpen(true);
        if (action == regrab) {
            // Catch the expanding background tab, then let it finish at
            // full size. This is still the same card, even after reversal.
            send(InputEvent::Magnify, ScrollPhase::Began);
            send(InputEvent::Magnify, ScrollPhase::Changed, -.012f);
            send(InputEvent::Magnify, ScrollPhase::Changed, .36f);
            send(InputEvent::Magnify, ScrollPhase::Ended);
        }
        const auto end = frame(.45f);
        if (action == reopen) {
            if (!app.isTabOverviewOpen() || bar.selected != home) return fail("Reopening chose a cancelled destination");
            app.setTabOverviewOpen(false, true);
        } else if (app.isTabOverviewOpen() || bar.selected != history || heading(end).scale != 1.f) {
            std::cerr << "Pinch=" << pinch << " interruption=" << action << " tab=" << bar.selected
                      << " expected=" << history << " scale=" << heading(end).scale << '\n';
            return fail("Finishing the transition early lost the chosen card");
        }
    }
    app.setViewport(1200, 800);
    app.selectTab(history);
    app.openBackgroundTab("safarium://start");
    bar.moveTab(history, 1);
    app.selectTab(int(bar.tabs.size()) - 1);
    app.setTabOverviewOpen(true, true);
    frame(.3f);
    if (bar.tabs.size() != 3 || bar.tabs[1].address != "safarium://history")
        return fail("Expected History between two Start Pages");
    app.closeTab(0);
    const auto moving = heading(frame(1.f / 120));
    auto pinch = [&](ScrollPhase phase, float mag) {
        auto event = InputEvent::signal(InputEvent::Magnify);
        event.x = moving.x + 140;
        event.y = moving.y + 45;
        event.phase = phase;
        event.magnification = mag;
        event.precise = true;
        app.onInput(event);
    };
    pinch(ScrollPhase::Began, 0);
    pinch(ScrollPhase::Changed, .015f);
    const auto picked = heading(frame());
    if (std::abs(picked.x - moving.x) > .1f || std::abs(picked.scale - moving.scale) > .001f)
        return fail("Pinching a moving card jumped to its destination");
    pinch(ScrollPhase::Changed, .85f);
    pinch(ScrollPhase::Ended, 0);
    frame(.4f);
    if (app.isTabOverviewOpen() || bar.tabs[bar.selected].address != "safarium://history")
        return fail("Pinching a moving card selected its neighbor");

    // After closing the first card, History moves from the second row over
    // the first. Drive the visible header, close button and New Tab tile.
    app.setViewport(1100, 700);
    enum class Action { tap, pinch, add, middle, close };
    for (auto action : {Action::tap, Action::pinch, Action::add, Action::middle, Action::close}) {
        app.setTabOverviewOpen(false, true);
        auto historyIndex = [&] {
            for (int i = 0; i < int(bar.tabs.size()); ++i)
                if (bar.tabs[i].address == "safarium://history") return i;
            return -1;
        };
        if (historyIndex() < 0) app.openBackgroundTab("safarium://history");
        for (int i = int(bar.tabs.size()); i < 5; ++i) app.openBackgroundTab("safarium://start");
        if (bar.tabs.size() != 5 || historyIndex() < 0) return fail("Missing second row");
        bar.moveTab(historyIndex(), 4);
        app.selectTab(3);
        app.setTabOverviewOpen(true, true);
        frame(.3f);
        app.closeTab(0);
        const auto crossing = frame(action == Action::add ? 2.f / 120 : 4.f / 120);
        Vec2 close{}, plus{};
        for (const auto& t : crossing.texts) {
            if (t.text == "sf:xmark" && t.sizePt == 10 && t.y > 100) close = {t.x, t.y};
            if (t.text == "sf:plus" && t.sizePt > 30) plus = {t.x, t.y};
        }
        if (!close.x || !plus.x) return fail("Missing moving card controls");
        // The moving header covers part of the Start Page in the row above.
        const lg::Rect covered{close.x, close.y - 8, 194, 58};
        for (const auto& t : crossing.texts) {
            if (t.text != "Privacy Report" && t.text != "Recently Viewed" && t.text != "Edit") continue;
            const auto c = t.clipRect;
            const Vec2 at{t.x, t.y};
            if (covered.contains(at) && (c.z <= 0 || c.w <= 0 || lg::Rect{c.x,c.y,c.z,c.w}.contains(at)))
                return fail("Start Page text bled through a crossing History card");
        }
        const Vec2 point = action == Action::add ? plus - Vec2{0, 43} :
                           action == Action::close ? close : close + Vec2{100, 9};
        auto send = [&](InputEvent::Type type, ScrollPhase phase = ScrollPhase::Unspecified, float mag = 0) {
            auto event = InputEvent::signal(type);
            event.x = point.x;
            event.y = point.y;
            event.phase = phase;
            event.magnification = mag;
            event.precise = true;
            app.onInput(event);
        };
        if (action == Action::pinch) {
            send(InputEvent::Magnify, ScrollPhase::Began);
            send(InputEvent::Magnify, ScrollPhase::Changed, .015f);
            send(InputEvent::Magnify, ScrollPhase::Changed, .85f);
            send(InputEvent::Magnify, ScrollPhase::Ended);
        } else {
            send(action == Action::middle ? InputEvent::MiddleMouseDown : InputEvent::MouseDown);
            send(action == Action::middle ? InputEvent::MiddleMouseUp : InputEvent::MouseUp);
        }
        frame(.5f);
        if (action == Action::middle || action == Action::close) {
            if (!app.isTabOverviewOpen() || historyIndex() >= 0 || bar.tabs.size() != 3)
                return fail("Closing a crossing card affected the card behind it");
        } else if (action == Action::add) {
            if (app.isTabOverviewOpen() || bar.tabs.size() != 5) return fail("New Tab click fell through");
        } else if (app.isTabOverviewOpen() || bar.selected != historyIndex()) {
            return fail("Selecting a crossing card opened the card behind it");
        }
    }
    return 0;
}

static int exercisePageTransitions(SafariumApp& app, Renderer& renderer, const fs::path& dir) {
    using namespace std::chrono_literals;
    auto& bar = app.toolbar();
    app.setDarkMode(false, true);
    app.setViewport(1200, 800);
    auto draw = [&] {
        app.tick(.01f);
        DrawList frame;
        app.buildDrawList(frame, renderer);
        std::this_thread::sleep_for(10ms);
        return frame;
    };
    auto capture = [&](const DrawList& frame, const std::string& name) {
        const auto* shots = std::getenv("SAFARIUM_TEST_TRANSITION_SHOTS");
        if (!shots) return true;
        return renderer.captureNextFrameToPNG((fs::path(shots) / (name + ".png")).string()) &&
               renderer.renderImmediate(frame, true);
    };
    auto fail = [](const char* message) { std::cerr << "Page transition failed: " << message << '\n'; return 1; };
    auto color = [](const Image& image) {
        std::vector<uint8_t> pixels;
        if (!image.readTopRowsRGBA(1, pixels) || pixels.size() < 4) return 0;
        return pixels[0] > pixels[2] + 60 ? 1 : pixels[2] > pixels[0] + 60 ? 2 : 0;
    };
    auto colors = [&](const DrawList& frame) {
        std::vector<int> result;
        for (auto& image : frame.images) {
            if (image.style.layer == ImageLayer::Backdrop && image.frame.w > 900 && image.frame.h > 500)
                result.push_back(color(image.image));
        }
        return result;
    };
    for (int i : {1, 2}) {
        auto file = dir / (std::to_string(i) + ".html");
        std::ofstream(file) << "<!doctype html><title>Page " << i << "</title><style>body{margin:0;height:100vh;"
            << "background:linear-gradient(" << (i == 1 ? "#ffaaaa,#ffeaea" : "#1133aa,#050533") << ")}</style><script>addEventListener('pageshow',()=>{"
            "document.body.style.background='white';"
            "setTimeout(()=>document.body.style.background='',250)})</script>";
        app.navigateActiveTab("file://" + file.string());
        int ready = 0;
        for (int j = 0; j < 300 && ready < 5; ++j) {
            const auto frame = draw();
            ready = !app.isActiveWebLoading() && colors(frame) == std::vector<int>{i} ? ready+1 : 0;
        }
        if (ready < 5) return fail("The test page did not paint");
        // The page changes from white after pageshow. Its pixels can be
        // ready before the animated toolbar tint that showWebMenu samples.
        const bool dark = i == 2;
        int tintFrames = 0;
        while (app.activeWebSlotForTesting().darkPage != dark && tintFrames < 60) {
            draw();
            ++tintFrames;
        }
        std::cout << "Page " << i << " toolbar appearance settled after " << tintFrames << " extra frames\n";
        if (app.activeWebSlotForTesting().darkPage != dark) return fail("Page appearance did not settle");
        auto menu = InputEvent::signal(InputEvent::ContextMenu);
        menu.x = 440; menu.y = 220;
        app.onInput(menu);
        for (int j = 0; j < 100 && !app.isWebContextMenuOpen(); ++j) draw();
        if (!app.isWebContextMenuOpen()) return fail("Missing CEF menu");
        const auto opened = draw();
        if (!capture(opened, i == 2 ? "dark" : "light")) return fail("Menu capture");
        if (std::none_of(opened.glassOverlay.begin(), opened.glassOverlay.end(), [&](auto& g) {
            return g.menuSurface && bool(g.darkMode) == (i == 2);
        })) return fail("Unexpected menu appearance");
        auto esc = InputEvent::signal(InputEvent::KeyDown);
        esc.keyCode = KeyCode::Escape;
        app.onInput(esc);
        draw();
    }
    auto scroll = [&](float dx, ScrollPhase phase, float y = 400, float dy = 0) {
        auto event = InputEvent::signal(InputEvent::Scroll);
        event.x = 600; event.y = y; event.phase = phase;
        event.precise = true; event.dx = dx; event.dy = dy;
        app.onInput(event);
    };
    for (int sign : {1, -1}) {
        const int from = sign == 1 ? 2 : 1, to = 3 - from;
        for (bool cancel : {true, false}) {
            scroll(32 * sign, ScrollPhase::Began);
            auto preview = draw();
            if (colors(preview) != std::vector<int>{1,2}) return fail("First swipe frame missing either page");
            scroll(615 * sign, ScrollPhase::Changed);
            preview = draw();
            if (!capture(preview, sign == 1 ? "back" : "forward")) return fail("Swipe capture");
            if (colors(preview) != std::vector<int>{1,2}) return fail("Wrong page while dragging");
            scroll(0, cancel ? ScrollPhase::Cancelled : ScrollPhase::Ended);
            bool settled = false;
            for (int j = 0; j < 120; ++j) {
                auto c = colors(draw());
                if (c == std::vector<int>{cancel ? from : to}) settled = true;
                else if (settled || c != std::vector<int>{1,2}) {
                    std::cerr << "direction " << sign << " cancel " << cancel << " frame " << j << " colors";
                    for (int value : c) std::cerr << " " << value;
                    std::cerr << '\n';
                    return fail("Blank or stale page during handoff");
                }
            }
            if (!settled || bar.tabs[bar.selected].title != "Page " + std::to_string(cancel ? from : to))
                return fail("History did not settle on expected page");
        }
    }
    // Give the offscreen renderer time to respond before releasing. Upload
    // targets own accepted drops, while plain page space navigates in place.
    const auto count = bar.tabs.size();
    DragEvent drop{};
    drop.x = 480;
    drop.y = 350;
    DragData payload;
    payload.isFile = true;
    payload.filePaths = {(dir / "1.html").string()};
    auto performDrop = [&] {
        if (!app.onDragEntered(drop, payload)) return false;
        for (int i = 0; i < 12; ++i) {
            draw();
            app.onDragUpdated(drop, payload);
        }
        return app.onDragPerformed(drop, payload);
    };
    auto waitTitle = [&](const char* title) {
        for (int i = 0; i < 200; ++i) {
            draw();
            if (bar.tabs[bar.selected].title == title && !app.isActiveWebLoading())
                return bar.tabs.size() == count;
        }
        return false;
    };
    if (!performDrop() || !waitTitle("Page 1")) {
        std::cerr << "After file drop, tab " << bar.selected << " of " << bar.tabs.size()
                  << " has title " << bar.tabs[bar.selected].title << "\n";
        return fail("File drop did not navigate the live tab");
    }
    payload = {};
    payload.isLink = true;
    payload.url = "file://" + (dir / "2.html").string();
    if (!performDrop() || !waitTitle("Page 2")) return fail("Link drop did not reuse the live tab");
    payload = {};
    payload.isFile = true;
    app.executeActiveTabJs(R"JS(
        addEventListener('dragover', e => { e.preventDefault(); e.dataTransfer.dropEffect = 'copy'; });
        addEventListener('drop', e => {
            e.preventDefault();
            document.title = 'Received ' + e.dataTransfer.files[0].name;
        }, {once:true});
        document.title = 'Drop ready';
    )JS");
    payload.filePaths = {(dir / "1.html").string()};
    if (!waitTitle("Drop ready") || !performDrop() || !waitTitle("Received 1.html"))
        return fail("Browser took a drop intended for an upload target");

    // Load two real documents into the inactive slot. CEF loading and title
    // callbacks must not take over the current page or its address editor.
    const auto visible = app.activeWebSlotForTesting().slotId;
    app.settingsStore().data().tabLayout = "compact";
    app.openBackgroundTab("safarium://start", false);
    for (int i = 0; i < 40; ++i) draw();
    if (bar.tabs.size() != count + 1 || bar.selected != 0) return fail("Background fixture changed selection");
    bar.focusAddress();
    const std::string address = bar.addressEditorText();
    for (int page : {1, 2}) {
        const auto target = bar.tabRect(1).center();
        drop.x = target.x;
        drop.y = target.y;
        payload.filePaths = {(dir / (std::to_string(page) + ".html")).string()};
        if (!performDrop()) return fail("Inactive tab refused a file");
        bool loaded = false;
        for (int i = 0; i < 300; ++i) {
            draw();
            if (bar.tabs.size() != count + 1 || bar.selected != 0 || app.activeWebSlotForTesting().slotId != visible ||
                bar.tabs[0].title != "Received 1.html" || !bar.editing() || bar.addressEditorText() != address)
                return fail("Background drop interrupted the visible page or address edit");
            if (bar.tabs[1].title == "Page " + std::to_string(page)) { loaded = true; break; }
        }
        if (!loaded) return fail("Dropped file did not load in the live background tab");
    }
    app.selectTab(1);
    for (int i = 0; i < 25; ++i) draw();
    auto back = InputEvent::signal(InputEvent::KeyDown);
    back.keyCode = KeyCode::LeftArrow;
    back.cmd = true;
    app.onInput(back);
    for (int i = 0; i < 300 && bar.tabs[1].title != "Page 1"; ++i) draw();
    if (bar.tabs[1].title != "Page 1" || bar.tabs[0].title != "Received 1.html")
        return fail("Dropped pages did not keep their own back history");
    app.closeTab(1);
    app.openHistoryPage();
    for (int i = 0; i < 15; ++i) draw();
    if (!capture(draw(), "history")) return fail("History capture");
    // The heading and the outline share the same swipe. Moving the pointer
    // over the rows before lifting must still deliver the cancellation.
    auto headingX = [](const DrawList& frame) {
        for (const auto& t : frame.texts) if (t.text == "History" && t.y > 52) return t.x;
        return -1.f;
    };
    const float origin = headingX(draw());
    if (origin < 0 || !bar.canGoBack) return fail("History swipe fixture has no preceding page");
    for (float startY : {400.f, 84.f}) {
        scroll(96, ScrollPhase::Began, startY);
        const auto preview = draw();
        if (std::abs(headingX(preview) - origin - 96) > 1)
            return fail("The History outline swallowed a horizontal swipe");
        scroll(0, ScrollPhase::Cancelled);
        for (int i = 0; i < 20; ++i) draw();
        if (std::abs(headingX(draw()) - origin) > .1f || bar.tabs[bar.selected].address != "safarium://history")
            return fail("Swipe ended over the History outline without returning home");
    }
    std::vector<HistoryEntry> entries;
    const auto now = notificationTime();
    for (int i = 0; i < 45; ++i)
        entries.push_back({"https://scroll.example/" + std::to_string(i), "Row " + std::to_string(i), 1, now});
    if (!app.historyStore().mergeImported(entries)) return fail("Could not populate History for scrolling");
    const auto beforeScroll = draw();
    auto row = std::find_if(beforeScroll.texts.begin(), beforeScroll.texts.end(), [](const auto& t) {
        return t.y > 300 && t.text.starts_with("Row ");
    });
    if (row == beforeScroll.texts.end()) return fail("History outline fixture row missing");
    scroll(1, ScrollPhase::Began, 400, -36);
    scroll(90, ScrollPhase::Changed, 400, -6);
    const auto scrolled = draw();
    scroll(0, ScrollPhase::Ended);
    if (std::abs(headingX(scrolled) - origin) > .1f ||
        std::none_of(scrolled.texts.begin(), scrolled.texts.end(), [&](const auto& t) {
            return t.text == row->text && std::abs(t.y - row->y + 42) < 1;
        })) return fail("A vertical History scroll lost movement or became a swipe");
    return exerciseOverviewInterruptions(app, renderer);
}

static int exerciseDownloads(SafariumApp& app, Renderer& renderer, const fs::path& dir, const std::string& page) {
    using namespace std::chrono_literals;
    auto fail = [](const char* reason) { std::cerr << "Downloads: " << reason << '\n'; return 1; };
    if (!page.starts_with("http://127.0.0.1:") || !page.ends_with("/index.html"))
        return fail("Expected isolated loopback server");
    // In the absence of accessibility coordinates, the icon must still
    // land in the Dock on this screen, including side and hidden Docks.
    const lg::Rect screen{-1300, 100, 1200, 900};
    DownloadDockLayout layout{DownloadDockLayout::Bottom, 48, 10, true, 2, 0};
    auto bottom = layout.target(screen, lg::Rect{-1300, 170, 1200, 800});
    ++layout.downloads;
    auto next = layout.target(screen, screen);
    if (bottom.y != 135 || next.y != 101 || next.x <= bottom.x || !screen.contains(next))
        return fail("Incorrect bottom or hidden Dock landing point");
    layout.side = DownloadDockLayout::Left;
    auto left = layout.target(screen, lg::Rect{-1230, 100, 1130, 870});
    layout.side = DownloadDockLayout::Right;
    auto right = layout.target(screen, lg::Rect{-1300, 100, 1130, 870});
    if (left.x != -1265 || right.x != -135 || left.y != right.y || !screen.contains(right))
        return fail("Incorrect side Dock landing point");

    const auto root = page.substr(0, page.rfind('/'));
    app.settingsStore().data().downloadsLocation = dir.string();
    WebEngine::shared().setDownloadsDirectory(dir.string());
    auto& bar = app.toolbar();
    app.setViewport(1200, 800);
    bool promptVisible = false, autoAllow = false;
    Vec2 allowPoint{}, cancelPoint{};
    auto until = [&](auto ready, std::chrono::seconds timeout = 8s) {
        auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            app.tick(.01f);
            DrawList frame;
            app.buildDrawList(frame, renderer);
            promptVisible = std::any_of(frame.texts.begin(), frame.texts.end(), [](const auto& label) {
                return label.text.starts_with("Do you want to allow downloads on") &&
                       label.text.find("127.0.0.1") != std::string::npos;
            });
            if (promptVisible) for (const auto& text : frame.texts) {
                if (text.text == "Allow") allowPoint = {text.x, text.y};
                if (text.text == "Cancel") cancelPoint = {text.x, text.y};
            }
            if (autoAllow && promptVisible) {
                auto allow = InputEvent::signal(InputEvent::KeyDown);
                allow.keyCode = KeyCode::Return;
                app.onInput(allow);
            }
            if (ready()) return true;
            std::this_thread::sleep_for(10ms);
        }
        return false;
    };
    auto loaded = [&] { return !app.isActiveWebLoading() && bar.tabs[bar.selected].title == "Local test"; };
    auto started = [&] {
        return !bar.downloads.entries.empty() && bar.downloads.entries.front().receivedBytes > 0 &&
               bar.downloads.entries.front().progress < 1.f;
    };
    auto validPayload = [](const fs::path& path) {
        std::ifstream file(path, std::ios::binary);
        std::string bytes(16384, ' ');
        for (int i = 0; i < 64; ++i)
            if (!file.read(bytes.data(), bytes.size()) || bytes != std::string(bytes.size(), char(i))) return false;
        return file.peek() == EOF;
    };
    auto finished = [&](const std::string& name) {
        const auto& entries = bar.downloads.entries;
        if (entries.empty()) return false;
        const auto id = entries.front().id;
        auto interrupted = [&] { return entries.empty() || entries.front().id != id || entries.front().canceled; };
        // Keep the transfer deadline. Chromium can report all bytes and leave
        // the row at 99% while the OS finishes processing the downloaded file.
        if (!until([&] { return interrupted() || entries.front().receivedBytes == 64 * 16384; }) ||
            interrupted()) return false;
        if (!until([&] { return interrupted() || entries.front().progress == 1.f; }, 15s)) {
            std::cerr << "Downloads: All bytes received, still awaiting completion of " << name << '\n';
            return false;
        }
        if (interrupted() || entries.front().receivedBytes != 64 * 16384) return false;
        return validPayload(dir / name);
    };

    app.navigateActiveTab(page);
    if (!until(loaded)) return fail("Opener did not load");
    auto pressDownload = [&](InputEvent::Type type, Vec2 p) {
        auto ev = InputEvent::signal(type);
        ev.x = p.x; ev.y = p.y;
        app.onInput(ev);
    };
    auto overlaySize = [&] {
        DrawList frame;
        app.buildDrawList(frame, renderer);
        return frame.uiOverlayRects.size();
    };
    auto clickWebLink = [&](const std::string& pathOrUrl, const std::string& downloadName = "",
                            bool targetBlank = false) {
        std::string js = "(()=>{const a=document.createElement('a');a.href='" + pathOrUrl + "';";
        if (!downloadName.empty()) js += "a.download='" + downloadName + "';";
        if (targetBlank) js += "a.target='_blank';";
        js += "document.body.append(a);a.click();a.remove()})()";
        Json args;
        args["expression"] = std::move(js);
        args["userGesture"] = true;
        app.activeWebSlotForTesting().tab->requestPageInfo("Runtime.evaluate", args, [](Json) {});
    };
    auto waitQuietNoPrompt = [&](std::chrono::milliseconds dur) {
        const auto deadline = std::chrono::steady_clock::now() + dur;
        return until([&] { return promptVisible || std::chrono::steady_clock::now() >= deadline; }) &&
               !promptVisible;
    };
    auto contextDownload = [&](const std::string& path, const std::string& command) {
        Json injectArgs;
        const bool image = command == "Save Image As…";
        injectArgs["expression"] =
            std::string("(()=>{const a=document.createElement('") + (image ? "img" : "a") +
            "');a.id='dl-ctx';a." + (image ? "src" : "href") + "='" + path + "';"
            "a.style.cssText='position:fixed;inset:0;width:100%;height:100%;display:block;z-index:999999';"
            "document.body.append(a);return a.decode ? a.decode() : true})()";
        injectArgs["awaitPromise"] = true;
        auto ready = std::make_shared<bool>(false);
        app.activeWebSlotForTesting().tab->requestPageInfo("Runtime.evaluate", injectArgs, [ready](Json) { *ready = true; });
        if (!until([&] { return *ready || promptVisible; }) || promptVisible) return false;
        auto cm = InputEvent::signal(InputEvent::ContextMenu);
        cm.x = 600.f; cm.y = 400.f;
        app.onInput(cm);
        if (!until([&] { return app.isWebContextMenuOpen(); })) return false;
        DrawList cmDraw;
        app.buildDrawList(cmDraw, renderer);
        auto dlItem = std::find_if(cmDraw.texts.begin(), cmDraw.texts.end(),
                                   [&](const auto& t) { return t.text == command; });
        if (dlItem == cmDraw.texts.end()) return false;
        pressDownload(InputEvent::MouseDown, {dlItem->x + 10.f, dlItem->y});
        pressDownload(InputEvent::MouseUp, {dlItem->x + 10.f, dlItem->y});
        Json rmArgs;
        rmArgs["expression"] = "document.getElementById('dl-ctx')?.remove()";
        app.activeWebSlotForTesting().tab->requestPageInfo("Runtime.evaluate", rmArgs, [](Json) {});
        return true;
    };
    if (std::getenv("SAFARIUM_TEST_DOWNLOAD_WINDOWS")) {
        (void)app.configureNativeApplication();
        const auto profile = app.browserProfile();
        SafariumApp other(false, profile), privateWindow(true, profile);
        other.setViewport(1000, 720);
        other.setDownloadsPopoverOpen(true, true);
        auto& panel = other.toolbar().downloads;
        auto key = [&](uint32_t code) {
            auto event = InputEvent::signal(InputEvent::KeyDown);
            event.keyCode = code;
            panel.input(event);
        };
        auto matches = [&](SafariumApp& window) {
            const auto& original = bar.downloads.entries;
            const auto& mirror = window.toolbar().downloads.entries;
            if (original.size() != mirror.size()) return false;
            for (size_t i = 0; i < original.size(); ++i) {
                const auto& a = original[i];
                const auto& b = mirror[i];
                if (a.sourceWindow != b.sourceWindow || a.id != b.id || a.path != b.path ||
                    a.name != b.name || a.detail != b.detail ||
                    a.receivedBytes != b.receivedBytes || a.totalBytes != b.totalBytes ||
                    a.progress != b.progress || a.canceled != b.canceled || a.paused != b.paused)
                    return false;
            }
            return true;
        };
        app.startDownloadOnActiveTab(root + "/second");
        if (!until(started)) return fail("Slow transfer did not start");
        if (!matches(other)) return fail("In-progress download missing from already-open Downloads panel");
        if (!privateWindow.toolbar().downloads.entries.empty() || !app.downloadsStore().entries().empty())
            return fail("Live transfer leaked outside the normal session");
        other.tick(.01f);
        DrawList frame;
        other.buildDrawList(frame, renderer);
        if (!panel.isOpen() || std::none_of(frame.texts.begin(), frame.texts.end(),
                [](const auto& text) { return text.text == "second.bin"; }))
            return fail("Peer popup did not draw the download");
        key(KeyCode::Home);
        key(KeyCode::Return);
        if (!until([&] { return bar.downloads.entries.front().paused; }) || !matches(other))
            return fail("Pause from the other window did not reach the download");
        {
            SafariumApp later(false, profile);
            if (!matches(later)) return fail("Window opened mid-transfer missed the paused download");
            key(KeyCode::Return);
            if (!until([&] { return !bar.downloads.entries.front().paused; }) || !matches(later))
                return fail("Resume from peer did not reach all windows");
        }
        if (!finished("second.bin") || !matches(other) || panel.entries.size() != 1 ||
            app.downloadsStore().entries().size() != 1)
            return fail("Completion lost or duplicated a shared row");
        key(KeyCode::ForwardDelete);
        if (!bar.downloads.entries.empty() || !panel.entries.empty() || !app.downloadsStore().entries().empty())
            return fail("Peer removal left the completed download in another window");
        app.startDownloadOnActiveTab(root + "/direct");
        if (!until(started) || !matches(other)) return fail("Missing second live download");
        auto cancel = panel.entries.front().cancel;
        if (!cancel) return fail("Peer had no cancellation control");
        cancel();
        if (!until([&] { return bar.downloads.entries.front().canceled; }) || !matches(other))
            return fail("Cancellation from peer was not reflected in the source window");
        const auto stoppedId = panel.entries.front().id;
        key(KeyCode::Home);
        key(KeyCode::Return);
        if (!until([&] { return started() && bar.downloads.entries.front().id != stoppedId &&
                                 !bar.downloads.entries.front().canceled; }) ||
            !matches(other) || panel.entries.size() != 1)
            return fail("Peer retry did not replace the stopped transfer");
        key(KeyCode::ForwardDelete);
        if (!waitQuietNoPrompt(400ms) || !panel.entries.empty() || !bar.downloads.entries.empty())
            return fail("A late callback restored a removed transfer");

        auto loadPeer = [&](SafariumApp& window) {
            window.setViewport(1000, 720);
            window.navigateActiveTab(page);
            return until([&] {
                window.tick(.01f);
                const auto& toolbar = window.toolbar();
                return !window.isActiveWebLoading() && toolbar.tabs[toolbar.selected].title == "Local test";
            });
        };
        if (!loadPeer(other) || !loadPeer(privateWindow)) return fail("Secondary download pages did not load");
        other.startDownloadOnActiveTab(root + "/blank");
        if (!until(started) || !matches(other)) return fail("Download did not propagate in reverse");
        other.setDownloadsPopoverOpen(true, true);
        key(KeyCode::Home);
        key(KeyCode::Return);
        if (!until([&] { return bar.downloads.entries.front().paused; })) return fail("Peer download did not pause");
        const auto firstOwner = panel.entries.front().sourceWindow;
        app.startDownloadOnActiveTab(root + "/second");
        if (!until([&] { return panel.entries.size() == 2 && started(); }) || !matches(other) ||
            panel.entries.front().sourceWindow == firstOwner || !panel.entries.back().paused)
            return fail("Concurrent downloads from different windows collided");
        // The selection in this panel must still refer to the first transfer.
        key(KeyCode::ForwardDelete);
        if (!matches(other) || panel.entries.size() != 1 || panel.entries.front().sourceWindow == firstOwner)
            return fail("Inserting a shared row changed the selected download");
        key(KeyCode::Home);
        key(KeyCode::ForwardDelete);
        privateWindow.startDownloadOnActiveTab(root + "/attachment");
        const auto& privateRows = privateWindow.toolbar().downloads.entries;
        if (!until([&] { return privateRows.size() == 1 && privateRows.front().receivedBytes > 0; }) ||
            !panel.entries.empty() || !bar.downloads.entries.empty())
            return fail("A private download appeared in a regular window");
        if (!until([&] { return privateRows.front().progress == 1.f; }) ||
            !validPayload(dir / "attachment.bin") || !app.downloadsStore().entries().empty() ||
            !panel.entries.empty() || !bar.downloads.entries.empty())
            return fail("Private download completion changed shared history");

        bar.newTab();
        app.navigateActiveTab(page);
        if (!until(loaded)) return fail("Could not load a movable download tab");
        app.startDownloadOnActiveTab(root + "/direct");
        if (!until(started) || !matches(other)) return fail("Movable download did not start");
        const auto id = panel.entries.front().id;
        const auto name = panel.entries.front().name;
        auto pause = panel.entries.front().setPaused;
        if (!pause) return fail("Movable download lacked pause controls");
        pause(true);
        if (!until([&] { return bar.downloads.entries.front().paused; })) return fail("Could not pause before move");
        app.transferTabForTesting(bar.selected, other, int(other.toolbar().tabs.size()));
        auto resume = bar.downloads.entries.front().setPaused;
        if (!resume) return fail("Moving a tab lost its download controls");
        resume(false);
        if (!until([&] { return !bar.downloads.entries.front().paused; }) || !matches(other) ||
            panel.entries.size() != 1 || panel.entries.front().id != id)
            return fail("Moving a tab duplicated or restarted the active download");
        other.onWindowClosed();
        if (!finished(name) || bar.downloads.entries.size() != 1 || bar.downloads.entries.front().id != id ||
            app.downloadsStore().entries().size() != 1)
            return fail("Closing the source window orphaned the shared download");
        return 0;
    }

    const bool saveAsOnly = std::getenv("SAFARIUM_TEST_DOWNLOAD_SAVE_AS");
    if (!saveAsOnly && !std::getenv("SAFARIUM_TEST_DOWNLOAD_NAME")) {
        clickWebLink("/preflight", "preflight.bin");
        if (!until([&] { return promptVisible; })) return fail("Missing webpage download prompt");
        auto escape = InputEvent::signal(InputEvent::KeyDown);
        escape.keyCode = KeyCode::Escape;
        app.onInput(escape);
        if (!until([&] { return !promptVisible; }) || !loaded() || !bar.downloads.entries.empty() ||
            fs::exists(dir / "preflight.bin"))
            return fail("Escape did not cancel a webpage download on its source page");
    }

    if (std::getenv("SAFARIUM_TEST_DOWNLOAD_NAME")) {
        auto escape = InputEvent::signal(InputEvent::KeyDown);
        escape.keyCode = KeyCode::Escape;
        // No Content-Disposition. The original renderer request is the
        // only source of the filename, including on the first approval.
        clickWebLink("/preflight", "canceled.txt");
        if (!until([&] { return promptVisible; })) return fail("Missing download attribute prompt");
        const auto wait = std::chrono::steady_clock::now() + 400ms;
        if (!until([&] { return std::chrono::steady_clock::now() >= wait; }) ||
            !promptVisible || !bar.downloads.entries.empty())
            return fail("Download attribute bypassed permission");
        app.onInput(escape);
        if (!until([&] { return !promptVisible; }) || !loaded() || fs::exists(dir / "canceled.txt")) {
            std::cerr << "Cancel diag: promptVisible=" << promptVisible
                      << " loading=" << app.isActiveWebLoading()
                      << " title=" << bar.tabs[bar.selected].title
                      << " exists=" << fs::exists(dir / "canceled.txt") << '\n';
            return fail("Cancel did not discard the renderer download");
        }

        clickWebLink("/named", "exported.txt");
        if (!until([&] { return promptVisible; }) || !bar.downloads.entries.empty())
            return fail("Missing permission after canceled renderer download");
        auto allow = InputEvent::signal(InputEvent::KeyDown);
        allow.keyCode = KeyCode::Return;
        app.onInput(allow);
        if (!until([&] { return !bar.downloads.entries.empty(); }) || !finished("exported.txt"))
            return fail("First approval lost the suggested download name or file contents");
        clickWebLink("/named", "remembered.txt");
        if (!until([&] { return promptVisible || bar.downloads.entries.size() == 2; }) ||
            promptVisible || !finished("remembered.txt") || !loaded())
            return fail("Remembered permission lost the next download or prompted twice");
        return 0;
    }

    if (saveAsOnly) {
        // Drive the actual context command, with the headless file panel
        // supplying the user's choice. Cancel once, then save a redirected
        // transfer to a different folder while a normal download also runs.
        auto& [options, reply] = app.filePanel.emplace();
        auto denied = app.settingsStore().siteSettingsForHost("localhost");
        denied.downloads = "Deny";
        app.settingsStore().setSiteSettingsForHost("localhost", denied);
        WebEngine::shared().applySettings(app.settingsStore().data());
        if (!contextDownload("/blocked-redirect", "Download Linked File As…"))
            return fail("Could not start the redirect to a blocked destination");
        if (!waitQuietNoPrompt(600ms)) return fail("A blocked destination asked for permission again");
        if (reply || !bar.downloads.entries.empty())
            return fail("Save As started a transfer to a blocked destination");
        auto saveAs = [&] {
            return contextDownload("/via-redirect", "Download Linked File As…") &&
                   until([&] { return reply || promptVisible; }) && reply && options.mode == FileDialogMode::SaveFile;
        };
        if (!saveAs()) {
            std::cerr << "Save As panel=" << bool(reply) << " permission prompt=" << promptVisible << '\n';
            return fail("Download Linked File As did not present a save panel");
        }
        if (!waitQuietNoPrompt(300ms) || !bar.downloads.entries.empty())
            return fail("A pending Save As prompted again or started a visible transfer");
        if (!app.cancelFileDialog() || !waitQuietNoPrompt(300ms) ||
            app.isFileDialogOpen() || !bar.downloads.entries.empty() || fs::exists(dir / "attachment.bin"))
            return fail("Canceling Download Linked File As left a row, panel or file behind");
        clickWebLink("/attachment", "ordinary.bin");
        if (!until([&] { return promptVisible || reply; }) || !promptVisible || reply)
            return fail("A webpage inherited the canceled Save As permission");
        auto escape = InputEvent::signal(InputEvent::KeyDown);
        escape.keyCode = KeyCode::Escape;
        app.onInput(escape);
        if (!until([&] { return !promptVisible; }) || !waitQuietNoPrompt(250ms) ||
            reply || !bar.downloads.entries.empty() || fs::exists(dir / "ordinary.bin"))
            return fail("Canceling a subsequent webpage download left an open transfer");
        if (!saveAs()) return fail("Missing Save As panel on the next download");
        const auto chosen = dir / "custom" / "Selected name.bin";
        fs::create_directories(chosen.parent_path());
        app.startDownloadOnActiveTab(root + "/direct");
        auto done = std::exchange(reply, {});
        done({FileDialogStatus::Accepted, {chosen.string()}, {}});
        if (!until([&] {
                return reply || (bar.downloads.entries.size() == 2 &&
                    std::all_of(bar.downloads.entries.begin(), bar.downloads.entries.end(),
                                [](const auto& item) { return item.progress == 1.f; }));
            }, 15s) || reply || !validPayload(chosen) || !validPayload(dir / "direct.bin") ||
            fs::exists(dir / "attachment.bin") || fs::exists(chosen.parent_path() / "attachment.bin"))
            return fail("Save As lost the chosen name, opened another panel or changed a concurrent download");
        if (!contextDownload("/icon-red.png", "Save Image As…") ||
            !until([&] { return bool(reply); }) || options.mode != FileDialogMode::SaveFile)
            return fail("Save Image As did not request a file panel");
        const auto image = chosen.parent_path() / "Renamed image.png";
        done = std::exchange(reply, {});
        done({FileDialogStatus::Accepted, {image.string()}, {}});
        if (!until([&] {
                const auto& first = bar.downloads.entries.front();
                return first.progress == 1.f && first.path == image.string();
            }, 15s) || !fs::is_regular_file(image) || fs::exists(dir / "icon-red.png"))
            return fail("Save Image As did not honor the selected image path");
        app.filePanel.reset();
        return 0;
    }

    // Permission checks under default "Ask" policy (before any "Allow" on 127.0.0.1).
    auto cancelAndClearDownload = [&] {
        if (!bar.downloads.entries.empty()) {
            if (auto cancel = bar.downloads.entries.front().cancel) cancel();
            if (!until([&] { return bar.downloads.entries.empty() || bar.downloads.entries.front().canceled; }))
                return false;
        }
        std::error_code ec;
        fs::remove(dir / "direct.bin", ec);
        app.downloadsStore().clear();
        app.syncDownloadsToUi();
        return true;
    };

    if (!waitQuietNoPrompt(350ms))
        return fail("A canceled renderer download asked twice");

    // 1) Non-link blank pages (Start Page / about:blank without awaitingLinkCommit) never show download prompt.
    bar.newTab();
    if (bar.tabs.size() != 2 || bar.selected != 1 || app.activeWebSlotForTesting().awaitingLinkCommit)
        return fail("NewTab did not open a non-link blank tab");
    if (!waitQuietNoPrompt(250ms) || !bar.downloads.entries.empty() || fs::exists(dir / "preflight.bin"))
        return fail("Start Page showed download prompt or started unsolicited download");
    app.navigateActiveTab("about:blank");
    if (!until([&] { return !app.isActiveWebLoading() && app.activeWebSlotForTesting().tab != nullptr; }) ||
        app.activeWebSlotForTesting().awaitingLinkCommit)
        return fail("about:blank did not settle as non-link blank page");
    // A cross-origin download attribute on about:blank is a navigation.
    // The response headers identify it as an attachment, unlike /preflight,
    // which must never be requested before a same-origin download is allowed.
    clickWebLink(root + "/blank", "unsolicited.bin");
    if (!waitQuietNoPrompt(500ms) || !bar.downloads.entries.empty() ||
        fs::exists(dir / "unsolicited.bin") || fs::exists(dir / "blank.bin"))
        return fail("about:blank showed download prompt or allowed unsolicited download");
    app.closeTab(1);
    if (bar.tabs.size() != 1 || bar.selected != 0 || !loaded())
        return fail("Closing blank test tab did not restore opener");

    // 2) Direct browser-initiated navigation from Start Page & Retry Download bypass "Ask".
    bar.newTab();
    if (bar.tabs.size() != 2 || bar.selected != 1) return fail("Missing Start Page tab for direct navigation test");
    app.navigateActiveTab(root + "/direct");
    if (!until([&] { return promptVisible || started(); }) || promptVisible)
        return fail("Direct address-bar navigation from Start Page showed download prompt");
    if (auto cancel = bar.downloads.entries.front().cancel) cancel();
    if (!until([&] { return bar.downloads.entries.front().canceled && bool(bar.downloads.entries.front().retry); }))
        return fail("Canceled direct download did not expose Retry callback");
    // A rejected restart must not replace the stopped row with a phantom
    // transfer or let an unrelated download claim that row later.
    const auto stopped = bar.downloads.entries.front().id;
    {
        auto onFirstDownload = [&](uint32_t key) {
            auto& panel = bar.downloads;
            panel.toggle();
            auto e = InputEvent::signal(InputEvent::KeyDown);
            e.keyCode = KeyCode::Home;
            panel.input(e);
            e.keyCode = key;
            panel.input(e);
            panel.close();
        };
        auto ss = app.settingsStore().siteSettingsForHost("127.0.0.1");
        ss.downloads = "Deny";
        app.settingsStore().setSiteSettingsForHost("127.0.0.1", ss);
        WebEngine::shared().applySettings(app.settingsStore().data());
        onFirstDownload(KeyCode::Return);
        if (!waitQuietNoPrompt(150ms) || !bar.downloads.entries.front().canceled)
            return fail("A denied retry left the stopped row stuck starting");
        ss.downloads = "Ask";
        app.settingsStore().setSiteSettingsForHost("127.0.0.1", ss);
        WebEngine::shared().applySettings(app.settingsStore().data());
        app.startDownloadOnActiveTab(root + "/named");
        if (!until(started) || bar.downloads.entries.size() != 2 ||
            bar.downloads.entries.back().id != stopped || !bar.downloads.entries.back().canceled)
            return fail("A new download replaced a stopped row after a denied retry");
        auto cancel = bar.downloads.entries.front().cancel;
        if (!cancel) return fail("Missing controls on the concurrent download");
        cancel();
        if (!until([&] { return bar.downloads.entries.front().canceled; }))
            return fail("Could not stop the concurrent download");
        onFirstDownload(KeyCode::ForwardDelete);
        if (bar.downloads.entries.size() != 1 || bar.downloads.entries.front().id != stopped ||
            !bar.downloads.entries.front().retry)
            return fail("Removing another download lost the original retry");
    }
    bar.downloads.entries.front().retry();
    if (!until([&] {
            return promptVisible ||
                   (!bar.downloads.entries.empty() && !bar.downloads.entries.front().canceled &&
                    bar.downloads.entries.front().receivedBytes > 0);
        }) ||
        promptVisible)
        return fail("Retry Download showed download prompt under Ask policy");
    if (bar.downloads.entries.size() != 1 || bar.downloads.entries.front().id == stopped)
        return fail("A successful retry did not replace the original stopped transfer");
    if (!cancelAndClearDownload()) return fail("Could not clear retried download");
    app.closeTab(1);

    // 3) Direct browser-initiated navigation from a loaded webpage bypasses "Ask".
    bar.newTab();
    app.navigateActiveTab(page);
    if (!until(loaded)) return fail("Secondary tab did not load opener for direct download navigation");
    app.navigateActiveTab(root + "/direct");
    if (!until([&] { return promptVisible || started(); }) || promptVisible)
        return fail("Direct address-bar navigation from loaded page showed download prompt");
    if (!cancelAndClearDownload()) return fail("Could not clear direct navigation download");
    app.closeTab(1);
    if (bar.tabs.size() != 1 || bar.selected != 0 || !loaded())
        return fail("Opener tab changed after secondary direct-download tab closed");

    // 4) Explicit browser actions (startDownloadOnActiveTab & Context Menu Download Linked File) bypass "Ask".
    app.startDownloadOnActiveTab(root + "/direct");
    if (!until([&] { return promptVisible || started(); }) || promptVisible)
        return fail("Explicit startDownload showed download prompt under Ask policy");
    if (!cancelAndClearDownload()) return fail("Could not clear explicit startDownload");

    if (!contextDownload("/direct", "Download Linked File"))
        return fail("Could not invoke Download Linked File");
    if (!until([&] { return promptVisible || started(); }) || promptVisible)
        return fail("Context Menu 'Download Linked File' showed download prompt under Ask policy");
    if (!cancelAndClearDownload()) return fail("Could not clear context-menu download");

    // The explicit command must not authorize a later page link to the same URL.
    clickWebLink("/direct");
    if (!until([&] { return promptVisible; }) || !bar.downloads.entries.empty() || bar.tabs.size() != 1)
        return fail("An explicit download changed the site's Ask permission");
    auto escape = InputEvent::signal(InputEvent::KeyDown);
    escape.keyCode = KeyCode::Escape;
    app.onInput(escape);
    if (!waitQuietNoPrompt(350ms) || !loaded() || !bar.downloads.entries.empty())
        return fail("Canceling a same-tab link did not preserve the source page");

    // 5) "Deny" policy silently blocks explicit actions and direct navigations without showing a popup.
    {
        auto ss = app.settingsStore().siteSettingsForHost("127.0.0.1");
        ss.downloads = "Deny";
        app.settingsStore().setSiteSettingsForHost("127.0.0.1", ss);
        WebEngine::shared().applySettings(app.settingsStore().data());
        app.startDownloadOnActiveTab(root + "/preflight");
        bar.newTab();
        app.navigateActiveTab(root + "/direct");
        const bool blocked = waitQuietNoPrompt(300ms) && bar.downloads.entries.empty() &&
                             !fs::exists(dir / "preflight.bin") && !fs::exists(dir / "direct.bin");
        app.closeTab(1);
        if (!blocked || !loaded())
            return fail("Deny policy allowed explicit/direct download or showed prompt");
        ss.downloads = "Ask";
        app.settingsStore().setSiteSettingsForHost("127.0.0.1", ss);
        WebEngine::shared().applySettings(app.settingsStore().data());
    }

    const size_t closedBefore = bar.recentlyClosed.size();
    app.openBackgroundTab(root + "/redirect");
    const auto background = std::chrono::steady_clock::now() + 350ms;
    if (!until([&] { return promptVisible || std::chrono::steady_clock::now() >= background; }) ||
        promptVisible || bar.selected != 0 || !bar.downloads.entries.empty())
        return fail("Background download showed a prompt or started on the opener");
    app.selectTab(1);
    if (!until([&] { return promptVisible; }) || !allowPoint.x || !cancelPoint.x)
        return fail("Missing download permission in the new tab");
    // Hold the decision through multiple Chromium progress updates.
    const auto hold = std::chrono::steady_clock::now() + 1200ms;
    if (!until([&] { return std::chrono::steady_clock::now() >= hold; })) return fail("Permission wait failed");
    pressDownload(InputEvent::MouseMove, {});
    auto before = overlaySize();
    pressDownload(InputEvent::MouseMove, allowPoint);
    auto allowHover = overlaySize();
    pressDownload(InputEvent::MouseMove, cancelPoint);
    auto cancelHover = overlaySize();
    std::cerr << "Download pending: selected=" << bar.selected << " tabs=" << bar.tabs.size()
              << " entries=" << bar.downloads.entries.size() << " overlays=" << before << "/"
              << allowHover << "/" << cancelHover << '\n';
    if (!promptVisible || bar.selected != 1 || bar.tabs.size() != 2 ||
        !app.activeWebSlotForTesting().awaitingLinkCommit || !bar.downloads.entries.empty() ||
        fs::exists(dir / "attachment.bin"))
        return fail("Pending download started or lost its blank tab before Allow");
    if (before != allowHover || before != cancelHover) return fail("Hover added a download button background");
    pressDownload(InputEvent::MouseDown, allowPoint);
    pressDownload(InputEvent::MouseUp, cancelPoint);
    if (!until([&] { return promptVisible; }) || !bar.downloads.entries.empty())
        return fail("Drag off Allow committed the choice");
    pressDownload(InputEvent::MouseDown, cancelPoint);
    pressDownload(InputEvent::MouseUp, cancelPoint);
    if (!until([&] { return !promptVisible && bar.tabs.size() == 1 && loaded(); }) ||
        !bar.downloads.entries.empty() || fs::exists(dir / "attachment.bin") ||
        bar.recentlyClosed.size() != closedBefore)
        return fail("Cancel left a transfer, a file or a download-only tab behind");
    // Repeat via Chromium's real target=_blank popup path, without
    // selecting the tab from the test or bypassing the permission sheet.
    clickWebLink("/redirect", "", true);
    if (!until([&] { return promptVisible; }) || bar.tabs.size() != 2 || bar.selected != 1 ||
        !app.activeWebSlotForTesting().awaitingLinkCommit || !bar.downloads.entries.empty())
        return fail("Redirect did not ask in its foreground blank tab");
    autoAllow = true;
    if (!until(started)) return fail("Redirect did not start a transfer");
    autoAllow = false;
    if (bar.tabs.size() != 1 || bar.selected != 0 || bar.tabs[0].address != page ||
        bar.recentlyClosed.size() != closedBefore)
        return fail("Download-only tab was retained or entered Recently Closed");
    app.openHistoryPage();
    if (bar.tabs.size() != 1 || bar.tabs[0].address != "safarium://history")
        return fail("Show All History did not stay in the current tab");
    if (!finished("attachment.bin")) return fail("Download failed after opening History");
    bar.onAction(BrowserToolbar::Action::Back, -1);
    if (!until(loaded)) return fail("Back from History did not restore the opener");

    // Open a real History context menu, even when ordinary links prefer foreground tabs.
    app.settingsStore().data().activateNewTabs = true;
    const auto child = page + "?from-history";
    if (!app.historyStore().mergeImported({{child, "Download source", 1, notificationTime()}}))
        return fail("Could not create History item");
    app.openHistoryPage();
    DrawList draw;
    app.buildDrawList(draw, renderer);
    auto row = std::find_if(draw.texts.begin(), draw.texts.end(), [](const auto& t) { return t.text == "Download source"; });
    if (row == draw.texts.end()) return fail("History item missing");
    auto menu = InputEvent::signal(InputEvent::ContextMenu);
    menu.x = row->x + 5; menu.y = row->y;
    app.onInput(menu);
    for (auto key : {KeyCode::Home, KeyCode::DownArrow, KeyCode::Return}) {
        auto event = InputEvent::signal(InputEvent::KeyDown);
        event.keyCode = key;
        app.onInput(event);
    }
    if (bar.tabs.size() != 2 || bar.selected != 0 || bar.tabs[0].address != "safarium://history" ||
        bar.tabs[1].address != child) return fail("History did not open the link in the background");
    app.selectTab(1);
    if (!until(loaded)) return fail("History link did not load");
    app.openHistoryPage();
    if (bar.selected != 1 || bar.tabs.size() != 2 || bar.tabs[1].address != "safarium://history")
        return fail("History switched to an existing History tab");
    bar.onAction(BrowserToolbar::Action::Back, -1);
    if (!until(loaded)) return fail("Could not return to source page");
    app.startDownloadOnActiveTab(root + "/second");
    if (!until(started) || bar.tabs.size() != 2 || bar.selected != 1)
        return fail("A download from a loaded document closed its source tab");
    app.closeTab(1);
    auto& entries = bar.downloads.entries;
    const auto id = entries.front().id;
    if (!entries.front().setPaused) return fail("Missing download controls after closing the source tab");
    auto pause = entries.front().setPaused;
    pause(true);
    if (!until([&] { return entries.front().paused; })) return fail("Pause did not reach Chromium");
    if (!entries.front().setPaused || !entries.front().onResumeAttempt) return fail("Missing resume controls");
    entries.front().onResumeAttempt();
    auto resume = entries.front().setPaused;
    resume(false);
    if (!finished("second.bin")) return fail("Download failed after closing the source tab");
    if (entries.front().id != id || entries.size() != 2)
        return fail("A slow resume restarted the transfer or duplicated the row");

    // Use the actual downloaded paths, but keep the desktop drag session out
    // of the unattended test. The test surface is exactly one row tall.
    DownloadPopover panel;
    panel.entries = entries;
    panel.toggle();
    panel.layout({300, 11}, 600, 140);
    auto settle = [&] { for (int i = 0; i < 60; ++i) panel.tick(1.f / 60); };
    settle();
    ElementContext ctx{};
    ctx.vpW = 600;
    ctx.vpH = 140;
    DrawList frame;
    panel.draw(ctx, frame, renderer);
    std::vector<std::string> drags, actions;
    bool accept = false;
    panel.onDragFiles = [&](const std::vector<std::string>& paths, const Image& icon) {
        drags.push_back(icon && paths.size() == 1 ? paths.front() : "");
        return accept;
    };
    panel.onAction = [&](int, const std::string& action) { actions.push_back(action); };
    auto pointer = [&](InputEvent::Type type, float x, int clicks = 1) {
        auto event = InputEvent::signal(type);
        event.x = x;
        event.y = 94;
        event.clickCount = clicks;
        event.dy = -52;
        panel.input(event);
    };
    pointer(InputEvent::MouseDown, 250);
    pointer(InputEvent::MouseMove, 253);
    pointer(InputEvent::MouseUp, 253, 2);
    if (!drags.empty() || actions != std::vector<std::string>{"open"}) return fail("Small move broke double-click");
    frame.clear();
    panel.draw(ctx, frame, renderer);
    const auto selection = std::find_if(frame.uiOverlayRects.begin(), frame.uiOverlayRects.end(),
        [](const auto& r) { return r.w > 275 && std::abs(r.h - 52) < .1f; });
    if (selection == frame.uiOverlayRects.end() || std::abs(selection->radius - 13) > .1f)
        return fail("Unexpected Downloads selection geometry");
    const float revealX = selection->x + selection->w - 16;
    pointer(InputEvent::MouseDown, revealX);
    pointer(InputEvent::MouseMove, revealX - 30);
    pointer(InputEvent::MouseUp, revealX);
    if (!drags.empty() || actions != std::vector<std::string>{"open", "reveal"}) return fail("Reveal started a drag");
    const auto first = panel.entries.front();
    for (int state = 0; state < 5; ++state) {
        auto& row = panel.entries.front();
        if (state == 0) row.progress = .5f;
        if (state == 1) row.paused = true;
        if (state == 2) row.canceled = true;
        if (state == 3) row.path.clear();
        pointer(InputEvent::MouseDown, 250);
        if (state == 4) row = panel.entries.back();
        pointer(InputEvent::MouseMove, 20);
        pointer(InputEvent::MouseUp, 270);
        row = first;
    }
    if (!drags.empty()) return fail("Unavailable or replaced download started a drag");
    pointer(InputEvent::MouseDown, 250);
    pointer(InputEvent::MouseMove, 260);
    pointer(InputEvent::MouseMove, 20);
    pointer(InputEvent::MouseMove, 270);
    pointer(InputEvent::MouseUp, 270, 2);
    if (drags != std::vector<std::string>{first.path} || actions.size() != 2 || !panel.isOpen())
        return fail("Rejected drag repeated or opened a file");
    pointer(InputEvent::Scroll, 250);
    settle();
    accept = true;
    pointer(InputEvent::MouseDown, selection->x + 26);
    pointer(InputEvent::MouseMove, 20);
    if (panel.isOpen() || drags != std::vector<std::string>{first.path, entries.back().path})
        return fail("Dragging a scrolled file icon did not send the correct file");
    return 0;
}

int exerciseUiFixes(SafariumApp& app, const fs::path& page, Renderer& renderer, const fs::path& outDir) {
    fs::create_directories(outDir);
    app.setViewport(1200, 800);
    app.onInput(InputEvent::signal(InputEvent::FocusGained));
    auto pump = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            app.tick(1.f / 60.f);
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.004, false);
            std::this_thread::sleep_for(std::chrono::milliseconds(6));
        }
    };
    auto title = [&]() -> std::string {
        return app.toolbar().tabs.empty() ? std::string{} : app.toolbar().tabs[app.toolbar().selected].title;
    };
    auto shot = [&](const std::string& name) -> bool {
        DrawList dl;
        app.buildDrawList(dl, renderer);
        dl.backdrop.viewportW = 1200.f;
        dl.backdrop.viewportH = 800.f;
        if (!renderer.renderImmediate(dl, true)) return false;
        const auto path = (outDir / name).string();
        return renderer.captureNextFrameToPNG(path) && renderer.renderImmediate(dl, true) && fs::exists(path);
    };

    // Use http://127.0.0.1 via SAFARIUM_VERIFY_UI_BASE_URL if provided, otherwise file://.
    const char* baseEnv = std::getenv("SAFARIUM_VERIFY_UI_BASE_URL");
    const std::string base = baseEnv ? std::string(baseEnv) : std::string{};
    const fs::path p1 = page.parent_path() / "ui_verify_p1.html";
    const fs::path p2 = page.parent_path() / "ui_verify_p2.html";
    {
        std::ofstream f(p1);
        f << "<!doctype html><html><head><title>Reddit - The heart of the internet</title>"
          << "<style>html,body{margin:0;padding:0;background:#f6f7f8;color:#111;font-family:-apple-system,sans-serif;}"
          << "header{position:fixed;top:0;left:0;right:0;height:56px;background:#ff4500;color:#fff;display:flex;align-items:center;padding:0 20px;font-weight:700;}"
          << "main{padding:80px 24px 2400px 24px;} input{font-size:18px;padding:6px 10px;width:320px;}</style></head><body>"
          << "<header>TOP HEADER y=0..56</header><main><input id='inp' value='hello world'></main>"
          << "<script>window.addEventListener('scroll',()=>{document.title='SCROLL:'+Math.round(window.scrollY);});"
          << "document.getElementById('inp').addEventListener('input',e=>{document.title='INP:'+e.target.value;});</script>"
          << "</body></html>";
    }
    {
        std::ofstream f(p2);
        f << "<!doctype html><html><head><title>safari for windows : r/Safari</title></head>"
          << "<body style='margin:0;background:#1e3a5f;color:#fff;padding:30px'><h1>Page 2</h1></body></html>";
    }
    const std::string url1 = base.empty() ? ("file://" + p1.string()) : (base + "/page1");
    const std::string url2 = base.empty() ? ("file://" + p2.string()) : (base + "/page2");

    app.navigateActiveTab(url1);
    for (int i = 0; i < 80 && title().find("Reddit") == std::string::npos; ++i) pump(6);

    auto click = [&](float x, float y) {
        auto mv = InputEvent::signal(InputEvent::MouseMove); mv.x = x; mv.y = y; app.onInput(mv);
        auto dn = InputEvent::signal(InputEvent::MouseDown); dn.x = x; dn.y = y; app.onInput(dn);
        auto up = InputEvent::signal(InputEvent::MouseUp); up.x = x; up.y = y; app.onInput(up);
    };

    // 1. Sidebar chevron dropdown (compare directly to user Image 1)
    {
        app.toolbar().layout(1200.f, 800.f);
        // Sidebar pill sits at x≈88..154, y=26; chevron is on the right half.
        click(142.f, 26.f);
        pump(25);
        if (!shot("01_sidebar_menu.png")) return 1;
        auto esc = InputEvent::signal(InputEvent::KeyDown); esc.keyCode = KeyCode::Escape; app.onInput(esc);
        pump(10);
    }

    // 2. Downloads popover (light & dark) with active, paused, and completed rows
    {
        app.toolbar().downloads.entries.clear();
        DownloadPopover::Entry e1; e1.name = "Safarium-Release.dmg"; e1.detail = "14.2 MB of 42.0 MB"; e1.progress = 0.34f; e1.totalBytes = 42000000; e1.receivedBytes = 14200000;
        DownloadPopover::Entry e2; e2.name = "Paused-Build.zip"; e2.detail = "Paused"; e2.progress = 0.55f; e2.paused = true;
        DownloadPopover::Entry e3; e3.name = "Archive.zip"; e3.detail = "1.1 MB"; e3.progress = 1.0f;
        app.toolbar().downloads.entries = {e1, e2, e3};
        app.setDownloadsPopoverOpen(true);
        pump(35);
        if (!shot("02_downloads_light.png")) return 1;
        app.setDarkMode(true);
        pump(45);
        if (!shot("03_downloads_dark.png")) return 1;
        app.setDownloadsPopoverOpen(false);
        app.setDarkMode(false);
        pump(45);
    }

    // 3. Website Settings popover (light & dark) + verify scroll behind is blocked
    {
        app.setWebsiteSettingsOpen(true, true);
        pump(25);
        if (!shot("04_website_settings_light.png")) return 1;
        for (int i = 0; i < 6; ++i) {
            auto sc = InputEvent::signal(InputEvent::Scroll);
            sc.x = 120.f; sc.y = 500.f; sc.dy = -120.f;
            app.onInput(sc);
        }
        pump(15);
        std::cout << "WS_SCROLL_TITLE=" << title() << "\n";
        if (title().starts_with("SCROLL:")) {
            std::cerr << "FAIL: Page scrolled behind Website Settings popup (" << title() << ")\n";
            return 2;
        }
        app.setDarkMode(true);
        pump(45);
        if (!shot("05_website_settings_dark.png")) return 1;
        app.setWebsiteSettingsOpen(false, true);
        app.setDarkMode(false);
        pump(45);
    }

    // 4. Cmd+Left/Right text editing + History menu + Cmd+Left/Right back/forward
    {
        // Click directly into the <input> so CEF browser gets focus and fires OnFocusedNodeChanged
        click(120.f, 150.f);
        pump(20);
        app.executeActiveTabJs("var el=document.getElementById('inp'); el.focus(); el.setSelectionRange(5,5);");
        pump(20);
        std::cout << "BEFORE_CMD_KEYS_TITLE=" << title() << "\n";
        auto sendKey = [&](uint32_t code, char ch, bool cmd) {
            auto k = InputEvent::signal(InputEvent::KeyDown);
            k.keyCode = code; k.ch = ch; k.cmd = cmd;
            if (ch && !cmd) k.text = std::string(1, ch);
            app.onInput(k);
        };
        sendKey(KeyCode::LeftArrow, 0, true);
        pump(20);
        sendKey(7, 'X', false); // kVK_ANSI_X = 7
        pump(20);
        std::cout << "AFTER_X_TITLE=" << title() << "\n";
        sendKey(KeyCode::RightArrow, 0, true);
        pump(20);
        sendKey(16, 'Y', false); // kVK_ANSI_Y = 16
        pump(20);
        std::cout << "CMD_EDIT_TITLE=" << title() << "\n";
        if (title() != "INP:Xhello worldY") {
            std::cerr << "FAIL: Cmd+Left/Right text editing produced '" << title() << "' instead of 'INP:Xhello worldY'\n";
            return 3;
        }
        app.executeActiveTabJs("document.getElementById('inp').blur();");
        pump(15);

        app.navigateActiveTab(url2);
        for (int i = 0; i < 80 && title().find("safari for windows") == std::string::npos; ++i) pump(6);
        const lg::Rect nav = app.toolbar().actionButtonFrame(safarium::ToolbarItem::backForward);
        const float backX = nav.w > 0 ? nav.x + 16.f : 185.f;
        const float backY = nav.h > 0 ? nav.center().y : 26.f;
        auto rc = InputEvent::signal(InputEvent::ContextMenu);
        rc.x = backX; rc.y = backY;
        app.onInput(rc);
        pump(20);
        if (!shot("06_history_menu.png")) return 1;
        auto esc = InputEvent::signal(InputEvent::KeyDown); esc.keyCode = KeyCode::Escape; app.onInput(esc);
        pump(10);

        auto cmdLeft = InputEvent::signal(InputEvent::KeyDown); cmdLeft.keyCode = KeyCode::LeftArrow; cmdLeft.cmd = true;
        app.onInput(cmdLeft);
        for (int i = 0; i < 80 && app.toolbar().tabs[0].address.find("page1") == std::string::npos &&
             app.toolbar().tabs[0].address.find("ui_verify_p1.html") == std::string::npos; ++i) pump(6);
        const std::string afterBack = app.toolbar().tabs[0].address;
        std::cout << "AFTER_CMD_LEFT_URL=" << afterBack << "\n";
        if (afterBack.find("page1") == std::string::npos && afterBack.find("ui_verify_p1.html") == std::string::npos) {
            std::cerr << "FAIL: Cmd+Left did not go back, url=" << afterBack << "\n";
            return 4;
        }
        auto cmdRight = InputEvent::signal(InputEvent::KeyDown); cmdRight.keyCode = KeyCode::RightArrow; cmdRight.cmd = true;
        app.onInput(cmdRight);
        for (int i = 0; i < 80 && app.toolbar().tabs[0].address.find("page2") == std::string::npos &&
             app.toolbar().tabs[0].address.find("ui_verify_p2.html") == std::string::npos; ++i) pump(6);
        const std::string afterFwd = app.toolbar().tabs[0].address;
        std::cout << "AFTER_CMD_RIGHT_URL=" << afterFwd << "\n";
        if (afterFwd.find("page2") == std::string::npos && afterFwd.find("ui_verify_p2.html") == std::string::npos) {
            std::cerr << "FAIL: Cmd+Right did not go forward, url=" << afterFwd << "\n";
            return 5;
        }
    }

    // 5. Find bar < | > drag-stretch visual check (chevrons & divider move with glass pill!)
    {
        auto cmdF = InputEvent::signal(InputEvent::KeyDown);
        cmdF.cmd = true; cmdF.ch = 'f';
        app.onInput(cmdF);
        pump(25);
        // Find bar < | > nav pill sits right of the centered search field (x≈855..895, y≈73)
        const float cx = 878.f, cy = 73.f;
        auto mv0 = InputEvent::signal(InputEvent::MouseMove); mv0.x = cx; mv0.y = cy; app.onInput(mv0);
        auto dn = InputEvent::signal(InputEvent::MouseDown); dn.x = cx; dn.y = cy; app.onInput(dn);
        pump(6);
        auto mv1 = InputEvent::signal(InputEvent::MouseMove); mv1.x = cx + 42.f; mv1.y = cy - 18.f; app.onInput(mv1);
        pump(12);
        if (!shot("07_findbar_drag.png")) return 6;
        auto up = InputEvent::signal(InputEvent::MouseUp); up.x = cx + 42.f; up.y = cy - 18.f; app.onInput(up);
        auto esc = InputEvent::signal(InputEvent::KeyDown); esc.keyCode = KeyCode::Escape; app.onInput(esc);
        pump(15);
    }

    // 6. Mid-swipe back gesture visual check (Page 2 -> Page 1: no squishing, no black flash)
    {
        auto sw = [&](ScrollPhase phase, float dx) {
            auto e = InputEvent::signal(InputEvent::Scroll);
            e.precise = true; e.phase = phase;
            e.x = 400.f; e.y = 400.f; e.dx = dx; e.dy = 0.f;
            app.onInput(e);
            pump(2);
        };
        sw(ScrollPhase::Began, 0.f);
        for (int i = 0; i < 12; ++i) sw(ScrollPhase::Changed, 28.f);
        if (!shot("08_swipe_mid.png")) return 7;
        sw(ScrollPhase::Cancelled, 0.f);
        pump(30);
    }

    // 7. Fast upward scroll overshoot -> verify pull-to-refresh spinner clears cleanly
    {
        auto sc = [&](ScrollPhase phase, float dy) {
            auto e = InputEvent::signal(InputEvent::Scroll);
            e.precise = true; e.phase = phase;
            e.x = 500.f; e.y = 300.f; e.dy = dy;
            app.onInput(e);
            pump(1);
        };
        sc(ScrollPhase::Began, 0.f);
        sc(ScrollPhase::Changed, 18.f);
        sc(ScrollPhase::Ended, 0.f);
        sc(ScrollPhase::MomentumBegan, 45.f);
        for (int i = 0; i < 6; ++i) sc(ScrollPhase::MomentumChanged, 38.f);
        sc(ScrollPhase::MomentumEnded, 0.f);
        pump(75);
        if (!shot("09_after_overshoot.png")) return 8;
    }
    return 0;
}

bool exerciseMacWindowPlacement(uintptr_t first, uintptr_t second);

static bool exerciseWindowHandleIsolation() {
#ifdef __APPLE__
    const int rc = runMacWindowTest([]() -> int {
        const uintptr_t winA = createMacOffscreenTestWindow(900, 600);
        const uintptr_t winB = createMacOffscreenTestWindow(900, 600);
        if (!winA || !winB || winA == winB) {
            destroyMacOffscreenTestWindow(winA);
            destroyMacOffscreenTestWindow(winB);
            return 1;
        }
        bool ok = true;
        {
            auto profile = std::make_shared<BrowserProfile>();
            profile->nativeLifecycle = true;
            SafariumApp appA(false, profile);
            SafariumApp appB(false, profile);

            // Unattached windows must never steal another window's handle via focusedTabWindow().
            appA.tick(0.016f);
            appA.onInput(InputEvent::signal(InputEvent::FocusGained));
            appA.onInput(InputEvent::signal(InputEvent::MouseDown));
            if (appA.nativeWindowHandleForTesting() != 0) ok = false;

            auto attachTitle = [](SafariumApp& app, uintptr_t win) {
                lg::detail::WindowAccess::attachWindowManagement(
                    app,
                    [](float, float, lg::WindowResizeOptions) { return false; },
                    [win](const std::string& title) { setMacOffscreenTestWindowTitle(win, title); },
                    [](bool) {});
            };
            attachTitle(appA, winA);
            attachTitle(appB, winB);

            // Resolving handles must bind each app strictly to its own OS window and restore its title.
            appA.tick(0.016f);
            appB.tick(0.016f);
            if (appA.nativeWindowHandleForTesting() != winA) ok = false;
            if (appB.nativeWindowHandleForTesting() != winB) ok = false;
            if (macOffscreenTestWindowTitle(winA) != appA.windowConfig().title) ok = false;
            if (macOffscreenTestWindowTitle(winB) != appB.windowConfig().title) ok = false;

            // Subsequent focus/mouse input must never overwrite a bound handle.
            appA.onInput(InputEvent::signal(InputEvent::FocusGained));
            appA.onInput(InputEvent::signal(InputEvent::MouseDown));
            if (appA.nativeWindowHandleForTesting() != winA) ok = false;

            // Duplicate-ownership guard: a third app pointing at an already-owned window is rejected.
            SafariumApp appDup(false, profile);
            attachTitle(appDup, winA);
            appDup.tick(0.016f);
            if (appDup.nativeWindowHandleForTesting() != 0) ok = false;

            // Closing a window clears its cached handle.
            appA.onWindowClosed();
            if (appA.nativeWindowHandleForTesting() != 0) ok = false;
            appB.onWindowClosed();
            appDup.onWindowClosed();
        }
        if (!exerciseMacWindowPlacement(winA, winB)) {
            std::cerr << "Window frame persistence, ownership or display fallback failed\n";
            ok = false;
        }
        destroyMacOffscreenTestWindow(winA);
        destroyMacOffscreenTestWindow(winB);
        return ok ? 0 : 1;
    });
    return rc == 0;
#else
    return true;
#endif
}

static int exerciseMenuDismissal(const fs::path& shots) {
    SafariumApp app(false);
    return runHeadlessSession(app, 2, [&](Renderer& renderer) -> int {
        auto fail = [](const char* message) { std::cerr << message << '\n'; return 1; };
        app.setViewport(834, 600);
        app.setReducedMotion(false);
        app.onInput(InputEvent::signal(InputEvent::FocusGained));
        auto& bar = app.toolbar();
        DrawList frame;
        auto draw = [&] { app.buildDrawList(frame, renderer); };
        auto capture = [&](const std::string& name) {
            if (shots.empty()) return true;
            fs::create_directories(shots);
            renderer.resize(1668, 1200, 2);
            return renderer.captureNextFrameToPNG((shots / (name + ".png")).string()) &&
                   renderer.renderImmediate(frame, true);
        };
        auto tick = [&](int frames) {
            for (int i = 0; i < frames; ++i) { app.tick(.025f); draw(); }
        };
        auto close = [&] {
            auto event = InputEvent::signal(InputEvent::KeyDown);
            event.keyCode = KeyCode::Escape;
            app.onInput(event);
            draw();
        };
        auto label = [&]() -> const DrawList::TextCall* {
            for (const auto& t : frame.texts) if (t.text == "Duplicate Tab") return &t;
            return nullptr;
        };
        auto glass = [&]() -> const GlassCmdGPU* {
            for (const auto& g : frame.glassOverlay)
                if (g.menuSurface && g.shapeCount == 1) return &g;
            return nullptr;
        };
        // History uses the window appearance. A wallpaper-free Start Page
        // intentionally keeps the toolbar light even in a dark window.
        app.historyStore().recordVisit("https://example.org/guide", "Menu fixture");
        app.openHistoryPage();
        draw();
        tick(12);
        for (bool dark : {false, true}) {
            const std::string prefix = dark ? "dark-" : "light-";
            app.setDarkMode(dark, true);
            bar.openTabContextMenu(bar.selected, {260, 150});
            draw();
            if (!bar.menuOpen() || !label() || !glass()) return fail("Tab menu did not open");
            if (bool(glass()->darkMode) != dark) return fail("Incorrect menu appearance for fixture");
            const auto initial = *label();
            const auto surface = *glass();
            if (!capture(prefix+"open")) return fail("Open capture failed");
            close();
            if (bar.menuOpen() || !label()) return fail("Dismissal must end tracking before the visual fade");
            tick(3);
            if (!label() || !glass() || std::abs(label()->color.w - initial.color.w * .5f) > .01f ||
                std::abs(glass()->shadowAlpha - surface.shadowAlpha * .5f) > .01f ||
                std::abs(glass()->transparency - (.5f + surface.transparency * .5f)) > .01f ||
                label()->x != initial.x || label()->y != initial.y)
                return fail("Menu text, glass or shadow did not fade in place");
            if (!capture(prefix+"half")) return fail("Midpoint capture failed");
            tick(4);
            if (label() || glass() || !capture(prefix+"closed")) return fail("Menu survived the fade");

            bar.openTabContextMenu(bar.selected, {260, 150});
            draw();
            auto outside = InputEvent::signal(InputEvent::MouseDown);
            outside.x = 710; outside.y = 320;
            app.onInput(outside);
            outside.type = InputEvent::MouseUp;
            app.onInput(outside);
            draw();
            if (bar.menuOpen() || !label()) return fail("Outside dismissal did not fade");
            tick(2);
            bar.openTabContextMenu(bar.selected, {455, 100});
            draw();
            if (!label() || label()->x == initial.x || label()->color.w != initial.color.w ||
                std::count_if(frame.texts.begin(), frame.texts.end(),
                    [](const auto& t) { return t.text == "Duplicate Tab"; }) != 1)
                return fail("A replacement menu inherited a fading layer");
            app.setReducedMotion(true);
            close();
            if (bar.menuOpen() || label()) return fail("Reduced Motion should dismiss immediately");
            app.setReducedMotion(false);

            auto row = std::find_if(frame.texts.begin(), frame.texts.end(),
                [](const auto& t) { return t.text == "Menu fixture"; });
            if (row == frame.texts.end()) return fail("History row missing");
            auto event = InputEvent::signal(InputEvent::ContextMenu);
            event.x = row->x + 6; event.y = row->y;
            app.onInput(event);
            draw();
            if (!glass() || bool(glass()->darkMode) != dark) return fail("Missing history context menu");
            close();
            tick(3);
            if (!glass() || std::abs(glass()->transparency - .5f) > .01f)
                return fail("History context menu did not fade");
            tick(4);
            if (glass()) return fail("History dismissal left a glass layer");

            for (bool detached : {false, true}) {
                DownloadPopover::Entry file;
                file.name = "Archive.zip";
                file.progress = 1.f;
                bar.downloads.entries = {file};
                app.setDownloadsPopoverOpen(true, true);
                DrawList popup;
                frame.popupTarget = detached ? &popup : nullptr;
                frame.popupRoom = detached ? 260.f : 0.f;
                auto render = [&](int frames = 0) {
                    do {
                        popup.clear();
                        if (frames) app.tick(.025f);
                        draw();
                    } while (--frames > 0);
                };
                auto& list = detached ? popup : frame;
                auto findItem = [&](const std::string& name) -> const DrawList::TextCall* {
                    for (const auto& text : list.texts) if (text.text == name) return &text;
                    return nullptr;
                };
                render(3);
                const auto* filename = findItem(file.name);
                if (!filename) return fail("Download missing from popover");
                auto click = InputEvent::signal(InputEvent::ContextMenu);
                click.x = filename->x + 5;
                click.y = filename->y;
                app.onInput(click);
                render();
                const auto* action = findItem("Remove From List");
                if (!bar.downloads.isContextMenuOpen() || !action)
                    return fail("Download context menu missing");
                const auto original = *action;
                const auto originalFrame = popup.popupFrame;
                auto escape = InputEvent::signal(InputEvent::KeyDown);
                escape.keyCode = KeyCode::Escape;
                app.onInput(escape);
                render();
                if (bar.downloads.isContextMenuOpen() || !bar.downloads.isOpen() || !findItem("Remove From List"))
                    return fail(detached ? "Detached download menu vanished on dismissal" :
                                           "Attached download menu vanished on dismissal");
                render(3);
                const auto* fading = findItem("Remove From List");
                if (!fading || std::abs(fading->color.w - .5f * original.color.w) > .01f ||
                    fading->x != original.x || fading->y != original.y || !findItem(file.name) ||
                    (detached && (popup.popupIgnoresMouse || popup.popupFrame.w < originalFrame.w ||
                                  popup.popupFrame.h < originalFrame.h)))
                    return fail("Download menu did not fade in place over an interactive popover");
                render(4);
                if (findItem("Remove From List") || !findItem(file.name))
                    return fail("Download menu survived dismissal or closed the popover");
                app.onInput(click);
                render();
                if (!bar.downloads.isContextMenuOpen()) return fail("Could not reopen download context menu");
                auto outside = InputEvent::signal(InputEvent::MouseDown);
                outside.x = 20; outside.y = 380;
                app.onInput(outside);
                outside.type = InputEvent::MouseUp;
                app.onInput(outside);
                render();
                if (!findItem("Remove From List")) return fail("Outside click skipped download menu dismissal");
                render(7);
                if (findItem("Remove From List")) return fail("Outside click left a stale menu");
                app.setDownloadsPopoverOpen(false, true);
                frame.popupTarget = nullptr;
                frame.popupRoom = 0;
                draw();
            }
        }
        return 0;
    });
}

void sendFavoriteOptionFlags(bool held);

static bool checkNarrowSidebar(Renderer& renderer, const fs::path& shots) {
    constexpr float width = Metrics::kWindowMinW, height = Metrics::kWindowMinH;
    renderer.resize(width * 2, height * 2, 2);
    WebEngine::shared().enableMockFallback();
    bool gridFits = true, titleFits = true, promptFits = true;
    for (std::string mode : {"compact", "separate", "vertical"}) {
        SafariumApp browser(false);
        browser.settingsStore().data().tabLayout = mode;
        browser.setViewport(width, height);
        browser.setReducedMotion(false);
        browser.onInput(InputEvent::signal(InputEvent::FocusGained));
        auto& bar = browser.toolbar();
        for (int i = 0; i < 8; ++i) {
            auto& tab = bar.tabs[bar.selected];
            tab.title = "Reference number " + std::to_string(i);
            tab.address = "https://books.example/" + std::to_string(i);
            bar.newTab();
        }
        browser.setSidebarMode(SidebarMode::Tabs);
        browser.toggleMuteTab(1);
        DrawList frame;
        auto draw = [&] {
            browser.tick(1.f / 60);
            browser.buildDrawList(frame, renderer);
        };
        auto capture = [&](const char* name) {
            const auto path = shots / (mode + "-" + name + ".png");
            return renderer.captureNextFrameToPNG(path.string()) && renderer.renderImmediate(frame, true);
        };
        // The visible tile centers must track the actual hit boxes for the current
        // pane width. A second easing curve here clips columns on open and crowds
        // them together on close, even though the settled screenshot looks fine.
        auto checkRow = [&] {
            auto header = std::find_if(frame.texts.begin(), frame.texts.end(), [](const auto& t) {
                return t.text == "Favorites" && t.sizePt == 20;
            });
            if (header == frame.texts.end()) return false;
            const float scale = std::min(Metrics::kStartColumnW, header->clipRect.z - 48) / Metrics::kStartColumnW;
            int count = 0;
            for (const auto& t : frame.texts) {
                if (!t.toolbarCoverage || t.sizePt != 11 || t.y < header->y + 90 || t.y > header->y + 130) continue;
                const float expected = header->x + (Metrics::kFavCellW * .5f +
                    count * (Metrics::kFavCellW + Metrics::kFavColGap)) * scale;
                if (std::abs(t.x - expected) > .65f) return false;
                if (++count == Metrics::kFavCols) return true;
            }
            return false;
        };
        for (int i = 0; i < 40; ++i) draw();
        for (bool open : {true, false, true}) {
            browser.setSidebarOpen(open);
            for (int i = 0; i < 8; ++i) {
                draw();
                if (!checkRow()) gridFits = false;
            }
            if (!capture(open ? "opening" : "closing")) return false;
        }
        for (int i = 0; i < 30; ++i) draw();
        const auto pointer = [&](float x, float y) {
            auto ev = InputEvent::signal(InputEvent::MouseMove);
            ev.x = x; ev.y = y; browser.onInput(ev);
        };
        pointer(90, 100);
        draw();
        auto fits = [&](const auto& t) {
            return renderer.measureTextWidth(t.text, t.sizePt, t.weight) * t.drawScale <= t.clipRect.z + .1f;
        };
        for (float row : {100.f, 132.f}) {
            if (std::none_of(frame.texts.begin(), frame.texts.end(), [&](const auto& t) {
                return t.text.starts_with("Ref") && t.text.ends_with("…") && t.y == row && fits(t);
            })) titleFits = false;
        }
        if (!capture("sidebar")) return false;
        for (bool active : {true, false}) {
            if (!active) browser.onInput(InputEvent::signal(InputEvent::FocusLost));
            for (int i = 0; i < 20; ++i) draw();
            if (mode == "compact" && std::none_of(frame.texts.begin(), frame.texts.end(), [&](const auto& t) {
                return t.text.starts_with("Search") && t.text.ends_with("…") && t.y < 50 && fits(t);
            })) promptFits = false;
        }
        browser.setReducedMotion(true);
        browser.setSidebarOpen(false);
        draw();
        if (!checkRow()) gridFits = false;

        // The address panel has a separate six-column grid. A resize must
        // update the rightmost icon on the first frame in either direction.
        browser.setReducedMotion(false);
        browser.onInput(InputEvent::signal(InputEvent::FocusGained));
        browser.setViewport(1200, 700);
        browser.setSidebarOpen(true, true);
        browser.navigateActiveTab("https://example.org/");
        for (int i = 0; i < 40; ++i) draw();
        bar.focusAddress();
        for (int i = 0; i < 40; ++i) draw();
        for (float paneWidth : {width, 1200.f}) {
            browser.setViewport(paneWidth, 700);
            draw();
            int count = 0;
            for (const auto& t : frame.texts) {
                if (!t.toolbarCoverage || t.sizePt != 10.75f) continue;
                if (++count == 6) {
                    // 38 pt inset and half of the 66 pt icon.
                    if (std::abs(t.x - (bar.addressPanel().right() - 71)) > .65f) {
                        std::cerr << mode << ": address favorites lagged the panel resize\n";
                        return false;
                    }
                    break;
                }
            }
            if (count != 6) return false;
            for (int i = 0; i < 30; ++i) draw();
        }
    }
    if (!gridFits) std::cerr << "Favorites shifted away from their slots during a sidebar slide\n";
    if (!titleFits) std::cerr << "A sidebar tab title was clipped before its ellipsis\n";
    if (!promptFits) std::cerr << "A compact address prompt overran its clip\n";
    return gridFits && titleFits && promptFits;
}

static bool checkFavoriteExpansion(Renderer& renderer, const fs::path& shots) {
    bool ok = true;
    for (bool panel : {false, true}) {
        SafariumApp browser(false);
        browser.setViewport(1200, 740);
        renderer.resize(2400, 1480, 2);
        browser.setReducedMotion(false);
        browser.onInput(InputEvent::signal(InputEvent::FocusGained));
        browser.historyStore().recordVisit("https://stories.example/first", "First story");
        browser.syncStoresToUi();
        DrawList frame;
        auto draw = [&] {
            browser.tick(1.f / 60);
            browser.buildDrawList(frame, renderer);
        };
        auto label = [&](const char* text) -> Vec2 {
            for (const auto& t : frame.texts) if (t.text == text && t.y > 60) return {t.x, t.y};
            return {-1, -1};
        };
        auto click = [&](Vec2 point) {
            for (auto type : {InputEvent::MouseDown, InputEvent::MouseUp}) {
                auto e = InputEvent::signal(type);
                e.x = point.x; e.y = point.y;
                browser.onInput(e);
            }
        };
        auto& bar = browser.toolbar();
        if (panel) {
            browser.navigateActiveTab("https://example.org/");
            for (int i = 0; i < 45; ++i) draw();
            bar.focusAddress();
        } else browser.onInput(InputEvent::signal(InputEvent::Cancel));
        for (int i = 0; i < 45; ++i) draw();
        const std::string name = panel ? "address" : "start";
        const auto collapsed = label("Recently Viewed");
        const auto original = bar.tabs[bar.selected].address;
        if (collapsed.x < 0 || label("Show All").x < 0) return false;
        bool crossed = false;
        for (bool expand : {true, false}) {
            const auto toggle = label(expand ? "Show All" : "Show Less");
            if (toggle.x < 0) return false;
            click(toggle + Vec2{-14, 0});
            for (int i = 0; i < 21; ++i) {
                draw();
                const float heading = label("Recently Viewed").y;
                if (heading < 0) return false;
                for (const auto& t : frame.texts) {
                    if (t.toolbarCoverage && t.sizePt == (panel ? 10.75f : 11.f) &&
                        t.color.w > .01f && std::min(t.y + 6, t.clipRect.y + t.clipRect.w) > heading - 10)
                        crossed = true;
                }
                if (i == 1) {
                    const auto file = shots / (name + (expand ? "-expanding.png" : "-collapsing.png"));
                    if (!renderer.captureNextFrameToPNG(file.string()) || !renderer.renderImmediate(frame, true)) return false;
                }
            }
            if (expand != (label("Recently Viewed").y > collapsed.y + 1)) return false;
        }
        if (crossed) {
            std::cerr << name << ": overflow favorites painted over the next section\n";
            ok = false;
        }
        click(label("Show All") + Vec2{-14, 0});
        draw();
        click(label("Recently Viewed") + Vec2{36, 0});
        if (bar.tabs[bar.selected].address != original || bar.editing() != panel) {
            std::cerr << name << ": a hidden favorite intercepted the next heading\n";
            ok = false;
        }
    }
    renderer.resize(2400, 1400, 2);
    return ok;
}

// Click the rendered tile before the reorder finishes. Its destination can
// still be occupied by a different icon, especially on the first frame of Escape.
static bool checkMovingFavoriteTargets(Renderer& renderer, const fs::path& shots) {
    using E = InputEvent;
    bool ok = true;
    for (bool panel : {false, true}) for (bool remove : {false, true}) {
        SafariumApp browser(false);
        browser.setViewport(1200, 700);
        browser.setReducedMotion(false);
        browser.onInput(E::signal(E::FocusGained));
        auto& bar = browser.toolbar();
        auto& store = browser.bookmarksStore();
        const auto before = store.inFolder("Favorites");
        if (before.size() < 4) return false;
        DrawList frame;
        auto draw = [&](int frames) {
            for (int n = 0; n < frames; ++n) {
                browser.tick(1.f / 60);
                browser.buildDrawList(frame, renderer);
            }
        };
        auto send = [&](E::Type type, Vec2 p) {
            auto e = E::signal(type);
            e.x = p.x; e.y = p.y; e.alt = remove;
            if (type == E::KeyDown) e.keyCode = KeyCode::Escape;
            browser.onInput(e);
        };
        auto center = [&](size_t i) -> Vec2 {
            for (const auto& t : frame.texts) {
                if (t.toolbarCoverage && t.text == before[i].title && t.y > 75 && t.y < 245)
                    return {t.x, t.y - (panel ? 46.5f : 50.f)};
            }
            return {-1, -1};
        };
        if (panel) {
            browser.navigateActiveTab("https://example.org/");
            draw(45);
            bar.focusAddress();
        } else browser.onInput(E::signal(E::Cancel));
        draw(45);
        send(E::MouseMove, {30, 340});
        draw(18);
        const auto source = center(0), destination = center(3);
        if (source.x < 0 || destination.x <= source.x) return false;
        const bool cancel = remove && !panel;
        send(E::MouseDown, source);
        send(E::MouseMove, destination);
        draw(cancel ? 20 : 1);
        if (cancel) send(E::KeyDown, destination);
        send(E::MouseUp, destination);
        draw(1);
        const int index = cancel ? 2 : 1;
        Vec2 point = center(index);
        if (point.x < 0) return false;
        const std::string name = std::string(panel ? "address" : "start") + (remove ? "-badge" : "-open");
        if (!renderer.captureNextFrameToPNG((shots / (name + "-returning.png")).string()) ||
            !renderer.renderImmediate(frame, true)) return false;
        if (remove) {
            const float inset = panel ? 27.f : 30.f;
            const auto mark = std::find_if(frame.texts.begin(), frame.texts.end(), [&](const auto& t) {
                return t.text == "sf:xmark" && t.sizePt == 9 &&
                    std::hypot(t.x - point.x + inset, t.y - point.y + inset) < 5.f;
            });
            if (mark == frame.texts.end()) return false;
            point = {mark->x, mark->y};
        }
        const auto original = bar.tabs[bar.selected].address;
        send(E::MouseDown, point);
        send(E::MouseUp, point);
        if (remove) {
            if (store.isBookmarked(before[index].url)) return false;
            draw(5);
            const auto fading = std::find_if(frame.texts.begin(), frame.texts.end(), [&](const auto& t) {
                return t.toolbarCoverage && t.text == before[index].title && t.drawScale > .68f &&
                       t.drawScale < .99f && t.color.w > .05f && t.color.w < .85f;
            });
            if (fading == frame.texts.end() ||
                !renderer.captureNextFrameToPNG((shots / (name + "-removing.png")).string()) ||
                !renderer.renderImmediate(frame, true)) {
                std::cerr << name << ": missing favorite removal transition\n";
                return false;
            }
        }
        draw(30);
        if (remove && center(index).x >= 0) return false;
        const auto after = store.inFolder("Favorites");
        if (bar.tabs[bar.selected].address != (remove ? original : before[index].url) ||
            after.size() != before.size() - size_t(remove) ||
            (remove && store.isBookmarked(before[index].url))) {
            std::cerr << name << ": click during reflow did not target the visible favorite\n";
            ok = false;
        }
    }
    return ok;
}

static int exerciseStartPageScrollBlur(const fs::path& shots) {
    fs::create_directories(shots);
    SafariumApp app(false);
    app.settingsStore().data().refractiveGlassToolbar = false;
    app.bookmarksStore().addBookmark("LinkedIn", "https://linkedin.com/", "Favorites");
    app.bookmarksStore().addBookmark("Yelp", "https://yelp.com/", "Favorites");
    app.bookmarksStore().addBookmark("TripAdvisor", "https://tripadvisor.com/", "Favorites");
    app.bookmarksStore().addBookmark("GitHub", "https://github.com/", "Favorites");
    app.bookmarksStore().addBookmark("YouTube", "https://youtube.com/", "Favorites");
    app.bookmarksStore().addBookmark("Facebook", "https://facebook.com/", "Favorites");
    app.bookmarksStore().addBookmark("Amazon", "https://amazon.com/", "Favorites");
    app.syncStoresToUi();
    return runHeadlessSession(app, 2, [&](Renderer& renderer) {
        app.setViewport(1200, 800);
        app.onInput(InputEvent::signal(InputEvent::FocusGained));
        InputEvent esc = InputEvent::signal(InputEvent::KeyDown);
        esc.keyCode = KeyCode::Escape;
        app.onInput(esc);
        // Add a second tab so the compact recessed tab track is drawn.
        InputEvent newTab = InputEvent::signal(InputEvent::KeyDown);
        newTab.ch = 't'; newTab.cmd = true;
        app.onInput(newTab);
        app.onInput(esc);
        auto step = [&](int n) {
            DrawList dl;
            for (int i = 0; i < n; ++i) { app.tick(1.f / 60.f); app.buildDrawList(dl, renderer); }
            return dl;
        };
        step(10);
        // Scroll Favorites directly beneath the 0..52pt Start Page toolbar.
        InputEvent sc = InputEvent::signal(InputEvent::Scroll);
        sc.x = 600; sc.y = 400; sc.dy = -130.f; sc.phase = ScrollPhase::Began;
        app.onInput(sc);
        sc.dy = -40.f; sc.phase = ScrollPhase::Changed;
        app.onInput(sc);
        DrawList dl = step(6);
        const GlassCmdGPU* scrollEdge = nullptr;
        for (const auto& g : dl.glassMain)
            if (g.toolbarSurface == 1u && g.refractionHeight == 0.f) { scrollEdge = &g; break; }
        if (!scrollEdge || scrollEdge->blurMix > .52f || scrollEdge->fillColor.w < .68f || scrollEdge->fillColor.x < .90f) {
            std::cerr << "Start Page scrolled toolbar must use tight ~9pt blur and light frosted veil\n";
            return 1;
        }
        const auto rawPath = (shots / "startpage_scrolled_metal.png").string();
        if (!renderer.captureNextFrameToPNG(rawPath) || !renderer.renderImmediate(dl, true)) {
            std::cerr << "Failed to capture scrolled Start Page Metal frame\n";
            return 1;
        }
        return 0;
    });
}

static int exerciseFavoriteMotion(const fs::path& shots) {
    fs::create_directories(shots);
    SafariumApp app(false);
    app.bookmarksStore().addBookmark("Alpha", "https://alpha.example/", "Favorites");
    app.bookmarksStore().addBookmark("Beta", "https://beta.example/", "Favorites");
    app.syncStoresToUi();
    return runHeadlessSession(app, 2, [&](Renderer& renderer) {
        if (!checkNarrowSidebar(renderer, shots)) return 1;
        app.setViewport(1200, 700);
        app.setReducedMotion(false);
        app.onInput(InputEvent::signal(InputEvent::FocusGained));
        DrawList frame;
        auto advance = [&](int frames) {
            for (int n = 0; n < frames; ++n) app.tick(1.f / 120);
            app.buildDrawList(frame, renderer);
        };
        auto pointer = [&](bool held, Vec2 p = {30, 340}, InputEvent::Type type = InputEvent::MouseMove) {
            auto e = InputEvent::signal(type);
            e.x = p.x; e.y = p.y; e.alt = held;
            app.onInput(e);
        };
        auto badges = [&] {
            std::vector<DrawList::TextCall> result;
            for (const auto& t : frame.texts)
                if (t.text == "sf:xmark" && t.tier == 2 && t.sizePt == 9 && t.y > 70) result.push_back(t);
            return result;
        };
        auto fail = [](const char* msg) { std::cerr << msg << '\n'; return 1; };
        for (bool panel : {false, true}) {
            if (panel) {
                WebEngine::shared().enableMockFallback();
                app.navigateActiveTab("https://example.org/");
                app.setDarkMode(true, true);
                advance(72);
                app.toolbar().focusAddress();
            }
            advance(72);
            const std::string prefix = panel ? "address_" : "start_";
            auto capture = [&](std::string name) {
                renderer.resize(2400, 1400, 2);
                const auto path = (shots / (prefix + name + ".png")).string();
                return renderer.captureNextFrameToPNG(path) && renderer.renderImmediate(frame, true) && fs::exists(path);
            };
            if (!badges().empty() || !capture("idle")) return fail("Unexpected badge at rest");
            sendFavoriteOptionFlags(true);
            advance(5);
            const auto entering = badges();
            if (entering.size() < 2 || entering[0].color.w <= .1f || entering[0].color.w >= .9f ||
                !capture("enter")) return fail("Missing intermediate favorite badge");
            sendFavoriteOptionFlags(false);
            advance(4);
            const auto reversing = badges();
            if (reversing.size() != entering.size() || reversing[0].color.w >= entering[0].color.w)
                return fail("Abrupt favorite badge reversal");
            sendFavoriteOptionFlags(true);
            advance(0);
            if (badges().size() != reversing.size() || badges()[0].color.w != reversing[0].color.w)
                return fail("Re-press reset the badge");
            advance(18);
            const auto held = badges();
            if (held.size() != entering.size() || held[0].color.w < .93f || !capture("held"))
                return fail("Favorite badge never reached full opacity");
            pointer(false); // macOS hover has no flags even while Option is down.
            advance(10);
            const auto moved = badges();
            if (moved.size() != held.size() || std::hypot(held[0].x-moved[0].x, held[0].y-moved[0].y) < .2f ||
                !capture("moved")) return fail("Held Option did not move the badge");
            auto tilted = std::find_if(frame.images.begin(), frame.images.end(), [&](const auto& image) {
                return image.frame.w == (panel ? 70.f : 76.f) && image.style.radius == 0;
            });
            if (tilted == frame.images.end()) return fail("Favorite artwork was not rotated");
            const auto center = tilted->frame.center();
            pointer(true, center, InputEvent::MouseDown);
            pointer(true, center + Vec2{9, 10});
            advance(4);
            // Pickup can reveal additional rows. Check the lifted tile and its neighbors directly.
            const auto dragging = badges();
            if (dragging.empty() || std::any_of(dragging.begin(), dragging.end(), [&](const auto& t) {
                    return std::abs(t.x - center.x) < 44 && std::abs(t.y - center.y) < 44;
                })) return fail("Dragged favorite kept its badge");
            pointer(true, center + Vec2{9, 10}, InputEvent::MouseUp);
            advance(32);
            if (badges().size() != held.size()) return fail("Released favorite did not rejoin the grid");
            sendFavoriteOptionFlags(false);
            advance(7);
            const auto leaving = badges();
            if (leaving.size() != held.size() || leaving[0].color.w >= held[0].color.w || !capture("exit"))
                return fail("Missing release fade");
            advance(9);
            if (!badges().empty()) return fail("Release left a badge behind");
            app.setReducedMotion(true);
            sendFavoriteOptionFlags(true);
            advance(1);
            const auto still = badges();
            advance(20);
            auto after = badges();
            if (still.size() < 2 || after.size() != still.size() || !std::equal(still.begin(), still.end(), after.begin(),
                [](const auto& a, const auto& b) { return a.x == b.x && a.y == b.y && a.color.w == b.color.w; })) {
                std::cerr << prefix << "still=" << still.size() << " after=" << after.size() << '\n';
                return fail("Reduced-motion favorites moved");
            }
            app.onInput(InputEvent::signal(InputEvent::FocusLost));
            advance(1);
            if (!badges().empty()) return fail("Focus loss left a favorite badge behind");
            app.setReducedMotion(false);
            app.onInput(InputEvent::signal(InputEvent::FocusGained));
        }
        if (!checkFavoriteExpansion(renderer, shots)) return fail("Favorite expansion failed");
        return checkMovingFavoriteTargets(renderer, shots) ? 0 : 1;
    });
}

static bool exerciseDescribedEditorVisual(const fs::path& shotDir) {
    fs::create_directories(shotDir);
    // Use a bitmap, not a symbol. An image-only foreground can disappear
    // on Metal even when the draw list contains a valid image command.
    const auto fixture = fs::path(std::getenv("SAFARIUM_PROFILE_DIR")) / "palette";
    fs::create_directory(fixture);
    std::ofstream(fixture / "manifest.json") << R"({"manifest_version":3,"name":"Example Shield Lite","version":"1","icons":{"16":"icon.png"},"action":{}})";
    constexpr unsigned char icon[] = {
        137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82, 0, 0,
        0, 16, 0, 0, 0, 16, 8, 2, 0, 0, 0, 144, 145, 104, 54, 0, 0, 0,
        30, 73, 68, 65, 84, 120, 156, 99, 248, 226, 41, 65, 18, 98, 24, 213, 64, 146,
        134, 255, 120, 1, 53, 52, 12, 66, 79, 15, 93, 13, 0, 208, 115, 118, 48, 207,
        7, 131, 73, 0, 0, 0, 0, 73, 69, 78, 68, 174, 66, 96, 130,
    };
    std::ofstream(fixture / "icon.png", std::ios::binary).write(reinterpret_cast<const char*>(icon), sizeof icon);
    auto profile = std::make_shared<BrowserProfile>();
    if (!profile->extensions.registerInstalled("shield", fixture.string())) return false;
    profile->settings.data().extensionToolbar.hidden = {"shield"};
    SafariumApp app(false, profile);
    int rc = runHeadlessSession(app, 2, [&](Renderer& renderer) -> int {
        app.setReducedMotion(false);
        app.setViewport(834, 690);
        app.setDarkMode(false, true);
        app.onInput(InputEvent::signal(InputEvent::FocusGained));
        DrawList frame;
        auto settle = [&] {
            // ModalSheet starts its transition on the first draw.
            app.buildDrawList(frame, renderer);
            for (int i = 0; i < 36; ++i) app.tick(1.f / 60);
            app.buildDrawList(frame, renderer);
        };
        auto fail = [](const char* msg) { std::cerr << msg << '\n'; return 1; };
        auto capture = [&](const std::string& filename) {
            renderer.resize(int(frame.backdrop.viewportW * 2), int(frame.backdrop.viewportH * 2), 2);
            const auto path = (shotDir / filename).string();
            return renderer.captureNextFrameToPNG(path) && renderer.renderImmediate(frame, true) && fs::exists(path);
        };
        auto label = [&](std::string_view name) {
            for (auto it = frame.texts.rbegin(); it != frame.texts.rend(); ++it)
                if (it->text == name && it->tier == 2) return Vec2{it->x, it->y};
            return Vec2{-1,-1};
        };
        auto point = [&](InputEvent::Type type, Vec2 pt) {
            auto ev = InputEvent::signal(type);
            ev.x = pt.x; ev.y = pt.y;
            app.onInput(ev);
        };
        auto click = [&](Vec2 pt) {
            point(InputEvent::MouseMove, pt);
            point(InputEvent::MouseDown, pt);
            point(InputEvent::MouseUp, pt);
            settle();
        };
        auto escape = [&] {
            auto key = InputEvent::signal(InputEvent::KeyDown);
            key.keyCode = KeyCode::Escape;
            app.onInput(key);
            settle();
        };
        settle();
        DescribedExtension plan;
        plan.name = "Universal Video Looper";
        plan.summary = "Universal Video Looper automatically loops HTML5 videos on any website you visit. You can easily toggle this behavior on or off using the extension's settings pop-up.";
        plan.sites = {"www.timeanddate.com", "example.com"};
        DescribedExtensionDraft draft(plan);
        draft.allowedSites = {"www.timeanddate.com"};
        app.openDescribedDraftForTesting(draft);

        settle();
        if (!capture("editor_light.png") || label("Delete").x < 0 || label("Cancel").x < 0 ||
            label("Done").x < 0 || label("Website Access").x < 0) return fail("Editor did not render");
        point(InputEvent::MouseMove, label("Delete"));
        settle();
        if (!capture("editor_light_hover_delete.png")) return 1;
        app.setDarkMode(true, true);
        settle();
        if (!capture("editor_dark.png")) return 1;
        click(label("Allow"));
        if (label("Deny").x < 0 || std::count_if(frame.texts.begin(), frame.texts.end(),
            [](const auto& t) { return t.text == "Allow"; }) < 2) return fail("Permission menu did not open");
        escape();
        click(label("Delete"));
        if (label("Delete Extension").x < 0) return fail("Missing delete confirmation");
        click(label("Cancel"));
        if (label("Delete Extension").x >= 0 || label("Website Access").x < 0)
            return fail("Cancelling deletion lost the editor");
        click(label("Describe a change…"));
        auto typed = InputEvent::signal(InputEvent::KeyDown);
        typed.ch = 'A';
        app.onInput(typed);
        settle();
        if (label("Build Changes").x < 0) return fail("Typing a change did not update the primary action");
        app.setViewport(834, 460);
        settle();
        const auto footer = label("Cancel");
        auto wheel = InputEvent::signal(InputEvent::Scroll);
        wheel.x = 417; wheel.y = 190; wheel.precise = true; wheel.dy = -300;
        app.onInput(wheel);
        settle();
        if (footer.y < 0 || footer.y >= 460 || footer.y != label("Cancel").y ||
            label("Deny").y < 0 || label("Deny").y >= footer.y - 34 || !capture("editor_short.png"))
            return fail("Short-window scrolling failed to expose the last site above the fixed footer");
        click(footer);
        if (label("Website Access").x >= 0) return fail("Editor Cancel did not dismiss");

        app.setViewport(1468, 540);
        WebEngine::shared().enableMockFallback();
        app.setDarkMode(false, true);
        app.navigateActiveTab("https://gemini.google.com/");
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        settle();
        auto& bar = app.toolbar();
        bar.onAction(BrowserToolbar::Action::CustomizeToolbar, -1);
        app.tick(.06f);
        app.buildDrawList(frame, renderer);
        if (std::none_of(frame.glassOverlay.begin(), frame.glassOverlay.end(), [](const auto& g) {
            return g.menuSurface && g.shadowBlur > 20 && g.shadowAlpha > 0 && g.clipRect.z == 0;
        }) || !capture("toolbar_opening.png")) return fail("Opening shadow clipped");
        settle();
        if (std::none_of(frame.glassOverlay.begin(), frame.glassOverlay.end(), [](const auto& g) {
            return g.menuSurface && g.shadowBlur > 20 && g.darkMode;
        })) return fail("Customize Toolbar ignored a dark page in a light window");
        if (!capture("toolbar_dark.png") || label("Home").x < 0 || !bar.customizing)
            return fail("Missing toolbar palette");
        for (const auto item : {safarium::ToolbarItem::startPage, safarium::ToolbarItem::history,
                                safarium::ToolbarItem::bookmarks, safarium::ToolbarItem::zoom,
                                safarium::ToolbarItem::webInspector}) {
            const std::string sym = "sf:" + safarium::toolbarItemSymbol(item);
            if (std::none_of(frame.texts.begin(), frame.texts.end(), [&](const auto& t) {
                return t.tier == 2 && t.text == sym;
            })) return fail(("Palette symbol diverged from toolbar symbol: " + sym).c_str());
        }
        auto panel = [&] {
            for (auto& g : frame.glassOverlay)
                if (g.menuSurface && g.shadowBlur > 20 && g.shapeCount) return g.shapes[0];
            throw std::runtime_error("Missing customization panel");
        };
        const auto resting = panel();
        const Vec2 title{resting.cx, resting.cy - resting.hy + 22};
        auto advance = [&](int count) {
            while (count--) {
                app.tick(1.f/60);
                app.buildDrawList(frame, renderer);
            }
        };
        point(InputEvent::MouseDown, title);
        point(InputEvent::MouseMove, title + Vec2{300,0});
        advance(12);
        if (panel().cx <= resting.cx || panel().stretchX != resting.stretchX || panel().stretchY != resting.stretchY ||
            label("Done").x <= resting.cx || bar.draggedItem || !capture("toolbar_translated.png"))
            return fail("Background drag must move the whole toolbar dialog at fixed size");
        point(InputEvent::MouseUp, title + Vec2{300,0});
        advance(9);
        if (panel().cx >= resting.cx || !capture("toolbar_rebound.png"))
            return fail("Toolbar dialog did not bounce past its resting point");
        advance(48);
        if (panel().cx != resting.cx || !bar.customizing) return fail("Toolbar dialog did not settle");
        using Item = safarium::ToolbarItem;
        const auto home = label("Home");
        const auto done = label("Done");
        auto glassAt = [&](Vec2 center, float minWidth) {
            return std::any_of(frame.glassOverlay.begin(), frame.glassOverlay.end(), [&](const auto& g) {
                const auto& shape = g.shapes[0];
                return g.shapeCount && std::abs(shape.cx - center.x) < 1 && std::abs(shape.cy - center.y) < shape.hy - 8 &&
                       shape.hx * 2 >= minWidth && shape.radius >= 12;
            });
        };
        auto darkDragAt = [&](Vec2 center) {
            return std::any_of(frame.glassOverlay.begin(), frame.glassOverlay.end(), [&](const auto& g) {
                const auto& shape = g.shapes[0];
                return g.darkMode && g.shapeCount && std::abs(shape.cx - center.x) < 1 &&
                       std::abs(shape.cy - center.y) < shape.hy - 8 && g.refractionAmount > 0 &&
                       g.fillColor.x < .25f && g.maxLuma <= .32f && g.rimHighlightAmount > 0;
            });
        };
        auto idlePaletteIsFlat = [&] {
            return std::none_of(frame.glassOverlay.begin(), frame.glassOverlay.end(), [&](const auto& g) {
                return g.shapeCount && !g.menuSurface && g.shapes[0].cy > 60 &&
                       g.shapes[0].cy < label("Done").y - 26;
            });
        };
        if (!idlePaletteIsFlat()) return fail("Idle palette or default set acquired drag glass");
        auto redraw = [&](float dt = 0) {
            if (dt > 0) app.tick(dt);
            app.buildDrawList(frame, renderer);
        };
        const auto shield = label("Example Shield");
        if (shield.x < 0 || label("Lite").y <= shield.y) return fail("Missing wrapped extension title");
        const Vec2 freeSpace{shield.x - 112, shield.y + 74};
        auto shieldCenter = [&]() {
            for (auto it = frame.images.rbegin(); it != frame.images.rend(); ++it)
                if (it->style.layer == ImageLayer::Overlay && it->image.width() == 16 &&
                    std::abs(it->frame.center().x - label("Example Shield").x) < 1) return it->frame.center();
            return Vec2{-1,-1};
        };
        const auto source = shieldCenter();
        if (source.x < 0) return fail("Missing extension artwork");
        point(InputEvent::MouseDown, shield);
        point(InputEvent::MouseMove, freeSpace);
        redraw();
        if ((shieldCenter() - source).len() > .1f || (label("Example Shield") - shield).len() > .1f)
            return fail("Pickup jumped from the pressed label");
        redraw(.045f);
        if (shieldCenter().x >= source.x || shieldCenter().x <= freeSpace.x || !capture("extension_pickup.png"))
            return fail("Missing intermediate pickup");
        settle();
        const auto floating = shieldCenter();
        if (std::abs(floating.x - freeSpace.x) > 1 || std::abs(floating.y - freeSpace.y + 26) > 1 ||
            !darkDragAt(floating) || !capture("extension_drag.png")) return fail("Extension lost its grip or glass");
        auto hasShield = [&](const char* file, Vec2 at) {
            auto img = loadImageFile(shotDir / file);
            if (!img || at.x < 5 || at.y < 5) return false;
            auto pixels = img.pixels();
            const size_t offset = (int(at.y * 2 - 8) * img.width() + int(at.x * 2)) * 4;
            return pixels.size() > offset + 2 && pixels[offset] > 180 && pixels[offset] > pixels[offset + 1] + 80;
        };
        if (!hasShield("extension_drag.png", floating)) return fail("Metal dropped the extension bitmap");
        auto captionAlpha = [&](std::string_view name) {
            for (auto it = frame.texts.rbegin(); it != frame.texts.rend(); ++it)
                if (it->tier == 2 && it->text == name) return it->color.w;
            return 0.f;
        };
        auto roundControl = [&](Vec2 center, std::string_view title) {
            if (frame.glassOverlay.empty()) return false;
            const auto& face = frame.glassOverlay.back().shapes[0];
            const auto caption = label(title);
            return captionAlpha(title) > .5f && std::abs(face.cx - center.x) < 1 && std::abs(face.cy - center.y) < 1 &&
                std::abs(face.hx - face.hy) < 1 && std::abs(face.radius - face.hy) < 1 &&
                face.hx >= 14 && face.hx <= 21 && std::abs(caption.x - face.cx) < 1 &&
                caption.y > face.cy + face.hy + 5;
        };
        if (!roundControl(floating, "Example Shield") || label("Lite").x != floating.x ||
            label("Lite").y <= label("Example Shield").y)
            return fail("Expected a round glass icon with both lines of the label below it");
        point(InputEvent::MouseUp, freeSpace);
        redraw();
        if ((floating - shieldCenter()).len() > .1f || !darkDragAt(floating))
            return fail("Invalid drop jumped home");
        redraw(.04f);
        const auto returning = shieldCenter();
        if (returning.x <= floating.x || returning.x >= source.x || !capture("extension_return.png") ||
            !hasShield("extension_return.png", returning)) return fail("Missing return artwork");
        point(InputEvent::MouseDown, shield);
        point(InputEvent::MouseMove, freeSpace);
        redraw();
        if ((returning - shieldCenter()).len() > .1f) return fail("Interrupted return jumped");
        app.onInput(InputEvent::signal(InputEvent::Cancel));
        settle();
        if (!idlePaletteIsFlat() || (source - shieldCenter()).len() > .1f || !bar.extensions.buttons.empty())
            return fail("Cancel left a duplicate extension");
        app.setReducedMotion(true);
        redraw(.016f);
        point(InputEvent::MouseDown, source);
        point(InputEvent::MouseMove, freeSpace);
        redraw();
        if ((shieldCenter() - freeSpace).len() > .1f || !darkDragAt(freeSpace))
            return fail("Reduced motion lost the moving extension");
        point(InputEvent::MouseMove, {370, 26});
        redraw();
        if (captionAlpha("Lite") > 0 || !darkDragAt({370, 26}))
            return fail("Reduced motion did not hide the caption on entry");
        point(InputEvent::MouseMove, freeSpace);
        redraw();
        if (captionAlpha("Lite") < .9f) return fail("Reduced motion left caption hidden on exit");
        app.onInput(InputEvent::signal(InputEvent::Cancel));
        redraw();
        if (!idlePaletteIsFlat() || (shieldCenter() - source).len() > .1f) return fail("Reduced motion left a return");
        app.setReducedMotion(false);
        settle();
        // Cross the toolbar boundary in both directions with the same bitmap.
        const Vec2 destination{380, 26};
        point(InputEvent::MouseDown, source);
        point(InputEvent::MouseMove, destination);
        redraw(.045f);
        const float fading = captionAlpha("Lite");
        if (fading <= 0 || fading >= .95f) return fail("Caption did not fade at toolbar entry");
        point(InputEvent::MouseMove, freeSpace);
        redraw();
        if (std::abs(captionAlpha("Lite") - fading) > .01f) return fail("Reversing the caption fade jumped");
        settle();
        if (captionAlpha("Lite") < .9f) return fail("Leaving the toolbar lost the caption");
        point(InputEvent::MouseMove, destination);
        settle();
        if (captionAlpha("Example Shield") > 0 || captionAlpha("Lite") > 0 ||
            !capture("extension_hover.png") || !hasShield("extension_hover.png", destination))
            return fail("Toolbar hover must hide both caption lines and retain the bitmap");
        point(InputEvent::MouseUp, destination);
        redraw(.045f);
        if (bar.extensions.buttons.size() != 1 || !capture("extension_landing.png") ||
            !hasShield("extension_landing.png", shieldCenter()))
            return fail("Extension disappeared before landing");
        settle();
        const auto slot = bar.extensions.cell(0).center();
        if (slot.x < 1 || bar.extensions.buttons[0].placeholder) return fail("Extension did not land");
        if (label("Example Shield").x >= 0) return fail("Toolbar extension stayed in the palette as inactive");
        point(InputEvent::MouseDown, slot);
        point(InputEvent::MouseMove, freeSpace);
        redraw();
        if (!capture("extension_first_frame.png") || !hasShield("extension_first_frame.png", slot) ||
            captionAlpha("Lite") > 0) return fail("Toolbar pickup lost the bitmap on its first frame");
        settle();
        if (!roundControl(freeSpace, "Example Shield") || !darkDragAt(freeSpace) ||
            !capture("extension_from_toolbar.png") || !hasShield("extension_from_toolbar.png", freeSpace))
            return fail("Toolbar extension lost its name or artwork");
        if (hasShield("extension_from_toolbar.png", source))
            return fail("Toolbar extension kept a duplicate copy in the palette");
        app.onInput(InputEvent::signal(InputEvent::FocusLost));
        redraw();
        if ((shieldCenter() - freeSpace).len() > .1f) return fail("Blur interrupted the return");
        app.onInput(InputEvent::signal(InputEvent::FocusGained));
        settle();
        if (bar.extensions.buttons.size() != 1 || !idlePaletteIsFlat() || label("Example Shield").x >= 0)
            return fail("Blur removed extension or left a palette duplicate");

        // Downloads shares a capsule with the neighboring actions in the recording.
        auto capsuleWidth = [&] {
            for (auto& glass : frame.glassMain) {
                auto& shape = glass.shapes[0];
                if (glass.shapeCount && shape.cx > 1300 && shape.hy > 14 && shape.hx > 36)
                    return shape.hx * 2;
            }
            return 0.f;
        };
        // Right-side extensions shift all native actions. Repeated layout at
        // the same pointer position must never accumulate another slot width.
        auto drawnShareX = [&] {
            for (const auto& text : frame.texts)
                if (text.tier == 1 && text.text == "sf:square.and.arrow.up" && text.y < 50) return text.x;
            return -1.f;
        };
        const auto share = bar.actionButtonFrame(Item::share).center();
        const auto restingWidth = capsuleWidth();
        point(InputEvent::MouseDown, slot);
        point(InputEvent::MouseMove, share);
        redraw();
        if (std::abs(capsuleWidth() - restingWidth) > 1 || std::abs(drawnShareX() - share.x) > 4)
            return fail("Extension insertion jumped at entry");
        redraw(.06f);
        const float opening = drawnShareX();
        const float shifted = bar.actionButtonFrame(Item::share).center().x;
        if (opening <= shifted + 3 || opening >= share.x - 3 || std::abs(capsuleWidth() - restingWidth) > 1 ||
            !capture("toolbar_gap_opening.png")) return fail("Native group must slide without expanding");
        point(InputEvent::MouseMove, freeSpace);
        redraw();
        if (std::abs(drawnShareX() - opening) > 1) return fail("Interrupted gap jumped on exit");
        redraw(.045f);
        if (drawnShareX() <= opening || drawnShareX() >= share.x + 3)
            return fail("Interrupted gap did not close smoothly");
        point(InputEvent::MouseMove, share);
        settle();
        if (captionAlpha("Lite") > 0 || bar.extensionZones.empty() || bar.extensionZones.front() != "trailing")
            return fail("Extension preview merged into native actions or retained its caption");
        point(InputEvent::MouseUp, share);
        settle();
        for (int i = 0; i < 60; ++i) {
            point(InputEvent::MouseMove, share);
            redraw(1.f / 120);
            if (std::abs(drawnShareX() - shifted) > 4 || std::abs(capsuleWidth() - restingWidth) > 1)
                return fail("Repeated layout pushed native actions into the tabs");
        }
        const auto extCell = bar.extensions.cell(0);
        if (extCell.x <= bar.actionGroup().frame.right() + 5 ||
            std::none_of(frame.glassMain.begin(), frame.glassMain.end(), [&](const auto& glass) {
                const auto& shape = glass.shapes[0];
                return glass.shapeCount && std::abs(shape.cx - extCell.center().x) < 1 &&
                    shape.hx >= 17 && shape.hx < 20 && shape.cx - shape.hx > bar.actionGroup().frame.right();
            }) || !capture("toolbar_gap_open.png")) return fail("Missing separate extension capsule");
        point(InputEvent::MouseDown, extCell.center());
        point(InputEvent::MouseMove, freeSpace);
        redraw(.06f);
        const float closing = drawnShareX();
        if (closing <= shifted + 3 || closing >= share.x - 3 || std::abs(capsuleWidth() - restingWidth) > 1 ||
            !capture("toolbar_gap_closing.png")) return fail("Native group did not slide back as a unit");
        settle();
        point(InputEvent::MouseUp, freeSpace);
        redraw(.045f);
        const auto extLanding = shieldCenter();
        if ((extLanding - freeSpace).len() <= 2 || !capture("extension_to_palette.png") ||
            !hasShield("extension_to_palette.png", extLanding))
            return fail("Toolbar extension did not animate landing into the palette");
        settle();
        if (!bar.extensions.buttons.empty() || std::abs(capsuleWidth() - restingWidth) > 1 ||
            std::abs(drawnShareX() - share.x) > 4 || label("Example Shield").x < 0 ||
            !capture("toolbar_gap_closed.png"))
            return fail("Removing an extension left a gap or missed returning to the palette");

        // The shield is both a standalone control and a movable action. While it
        // lives in the toolbar it must not appear in the palette until dragged back.
        auto paletteLimitY = [&] {
            const float y = label("… or drag the default set into the toolbar.").y;
            return y > 0 ? y : 1e6f;
        };
        auto paletteLabel = [&](std::string_view text) {
            const float maxY = paletteLimitY();
            for (const auto& t : frame.texts)
                if (t.tier == 2 && t.text == text && t.y < maxY) return Vec2{t.x, t.y};
            return Vec2{-1,-1};
        };
        auto paletteItem = [&](std::string_view text) {
            const auto pt = paletteLabel(text);
            return pt.x >= 0 ? Vec2{pt.x, pt.y - 26} : Vec2{-1,-1};
        };
        const auto initialShield = bar.actionButtonFrame(Item::privacyReport).center();
        const auto shieldTarget = share - Vec2{6, 0};
        if (paletteItem("Privacy Report").x >= 0 || initialShield.x <= 0)
            return fail("Visible Privacy Report should not be shown in the palette");
        point(InputEvent::MouseDown, initialShield);
        point(InputEvent::MouseMove, freeSpace);
        point(InputEvent::MouseUp, freeSpace);
        settle();
        const auto privacy = paletteItem("Privacy Report");
        if (bar.customization->isVisibleInToolbar(Item::privacyReport) || privacy.x < 0)
            return fail("The actual standalone shield did not return to the palette");
        point(InputEvent::MouseDown, privacy);
        point(InputEvent::MouseMove, shieldTarget);
        redraw(.06f);
        if (capsuleWidth() <= restingWidth || capsuleWidth() >= restingWidth + 36)
            return fail("Privacy Report did not animate its insertion gap");
        settle();
        if (std::abs(capsuleWidth() - restingWidth - 36) > 1 ||
            bar.customization->isVisibleInToolbar(Item::privacyReport) || !capture("privacy_gap.png"))
            return fail("Privacy Report did not preview exactly one uncommitted slot");
        point(InputEvent::MouseMove, freeSpace);
        settle();
        if (std::abs(capsuleWidth() - restingWidth) > 1 || bar.actionButtonFrame(Item::privacyReport).w > 0)
            return fail("Shield preview survived leaving the toolbar");
        point(InputEvent::MouseMove, shieldTarget);
        settle();
        const auto preview = bar.actionButtonFrame(Item::privacyReport);
        point(InputEvent::MouseUp, shieldTarget);
        settle();
        if (preview.w < 30 || bar.customization->showsStandalonePrivacyShield() ||
            bar.actionButtonFrame(Item::privacyReport).x != preview.x || paletteItem("Privacy Report").x >= 0)
            return fail("Privacy Report landed outside the previewed slot or remained in the palette");
        point(InputEvent::MouseDown, preview.center());
        point(InputEvent::MouseMove, initialShield);
        settle();
        if (bar.actionButtonFrame(Item::privacyReport).x > 600 || std::abs(capsuleWidth() - restingWidth) > 1)
            return fail("Shield did not preview its independent toolbar group");
        point(InputEvent::MouseUp, initialShield);
        settle();
        if (!bar.customization->showsStandalonePrivacyShield()) return fail("Shield did not return to its group");

        const auto downloads = bar.actionButtonFrame(Item::downloads).center();
        const auto originalWidth = capsuleWidth();
        const Vec2 outside{downloads.x - 55, 190};
        if (paletteLabel("Downloads").x >= 0) return fail("Toolbar Downloads should not appear in the palette");
        point(InputEvent::MouseDown, downloads);
        point(InputEvent::MouseMove, outside);
        redraw();
        if (std::none_of(frame.texts.begin(), frame.texts.end(), [&](const auto& text) {
                return text.tier == 2 && text.text == "sf:arrow.down.circle" && text.color.w > .5f &&
                    std::abs(text.x - downloads.x) < 4 && std::abs(text.y - downloads.y) < 4;
            })) return fail("First toolbar pickup frame lost the Downloads icon");
        if (originalWidth <= 100 || std::abs(capsuleWidth() - originalWidth) > 1)
            return fail("Shared capsule jumped on pickup");
        redraw(.06f);
        const float between = capsuleWidth();
        settle();
        if (between >= originalWidth || between <= capsuleWidth() || !darkDragAt(outside) ||
            !roundControl(outside, "Downloads") || label("×").x >= 0 ||
            !capture("downloads_drag.png")) return fail("Missing Downloads label or reflow, or unexpected removal badge");
        const auto downloadsBeforeDrop = paletteLabel("Downloads");
        point(InputEvent::MouseUp, outside);
        redraw(.045f);
        const auto downloadsMidFlight = paletteLabel("Downloads");
        if (downloadsMidFlight.x < 0 || (downloadsMidFlight - downloadsBeforeDrop).len() <= 2 ||
            !capture("downloads_return_to_palette.png"))
            return fail("Downloads did not animate into its palette slot on drop");
        settle();
        if (bar.customization->isVisibleInToolbar(Item::downloads) || !idlePaletteIsFlat() ||
            paletteLabel("Downloads").x < 0)
            return fail("Downloads did not land cleanly in the palette");
        const auto currentDone = label("Done");
        if (!glassAt(currentDone, 80)) return fail("Done did not use the shared glass capsule");
        point(InputEvent::MouseMove, currentDone);
        point(InputEvent::MouseDown, currentDone);
        app.tick(1.f / 60);
        app.buildDrawList(frame, renderer);
        if (std::none_of(frame.glassOverlay.begin(), frame.glassOverlay.end(), [&](const auto& g) {
            return g.shapeCount && std::abs(g.shapes[0].cx - currentDone.x) < 1 && g.pressAmount > 0;
        })) return fail("Done did not light up on press");
        point(InputEvent::MouseMove, {currentDone.x - 95, currentDone.y});
        point(InputEvent::MouseUp, {currentDone.x - 95, currentDone.y});
        settle();
        if (!bar.customizing) return fail("Dragging off Done dismissed the panel");
        const auto currentHome = label("Home");
        point(InputEvent::MouseDown, currentHome);
        point(InputEvent::MouseMove, {1100, 26});
        app.onInput(InputEvent::signal(InputEvent::Cancel));
        point(InputEvent::MouseUp, {1100, 26});
        settle();
        if (bar.draggedItem || bar.customization->isVisibleInToolbar(Item::home))
            return fail("A cancelled palette drag committed its preview");
        click(label("Home"));
        if (bar.customization->isVisibleInToolbar(Item::home)) return fail("Home changed on click");
        const Vec2 target{1200, 26};
        const auto withoutHome = capsuleWidth();
        point(InputEvent::MouseDown, label("Home"));
        point(InputEvent::MouseMove, target);
        redraw(.06f);
        if (capsuleWidth() <= withoutHome || capsuleWidth() >= withoutHome + 36)
            return fail("Native insertion did not open a gap during hover");
        settle();
        if (std::abs(capsuleWidth() - withoutHome - 36) > 1)
            return fail("Native hover did not reserve the destination cell");
        if (!glassAt(target, 32) || !darkDragAt(target) || captionAlpha("Home") > 0 ||
            bar.customization->isVisibleInToolbar(Item::home))
            return fail("Palette did not preview a complete button before drop");
        point(InputEvent::MouseUp, target);
        redraw();
        if (!darkDragAt(target)) return fail("Valid drop discarded the lifted button");
        redraw(.04f);
        if (!capture("toolbar_landing.png") || captionAlpha("Home") > 0 ||
            std::any_of(frame.texts.begin(), frame.texts.end(), [](const auto& text) {
                return text.tier == 1 && text.text == "sf:house" && text.color.w > .01f;
            }))
            return fail("Missing intermediate toolbar landing");
        settle();
        if (!bar.customization->isVisibleInToolbar(Item::home) || label("Home").x >= 0)
            return fail("Home was not added or stayed in the palette");
        const auto nav = bar.navigationGroup().frame;
        const Vec2 grab{nav.right() - 8, nav.center().y};
        const Vec2 drop{grab.x + 58, 220};
        point(InputEvent::MouseDown, grab);
        point(InputEvent::MouseMove, drop);
        settle();
        const Vec2 lifted = nav.center() + (drop - grab);
        if (!glassAt(lifted, 64) || !darkDragAt(lifted) || !capture("toolbar_drag.png")) return fail("Navigation pill lost grab offset or glass");
        for (const auto& glyph : {"sf:chevron.left", "sf:chevron.right"})
            if (std::none_of(frame.texts.begin(), frame.texts.end(), [&](const auto& text) {
                return text.tier == 2 && text.text == glyph && std::abs(text.y - lifted.y) < 3 &&
                       std::abs(text.x - lifted.x) < nav.w / 2;
            })) return fail("Navigation drag lost a chevron");
        const Vec2 overWhite{drop.x, 485};
        point(InputEvent::MouseMove, overWhite);
        settle();
        if (!darkDragAt(nav.center() + (overWhite - grab)) || !capture("toolbar_drag_white.png"))
            return fail("Dragged group lost dark glass when it crossed the sheet edge");
        escape();
        if (bar.draggedItem || !bar.customization->isVisibleInToolbar(Item::backForward))
            return fail("Escape did not restore the dragged group");
        point(InputEvent::MouseDown, grab);
        point(InputEvent::MouseMove, drop);
        point(InputEvent::MouseUp, drop);
        settle();
        if (bar.customization->isVisibleInToolbar(Item::backForward) || paletteLabel("Back/Forward").x < 0)
            return fail("Dropped group was not removed into the palette");
        auto reset = label("… or drag the default set into the toolbar.");
        const Vec2 strip{reset.x + 70, reset.y + 55};
        click(strip);
        if (!bar.customization->isVisibleInToolbar(Item::home)) return fail("Click reset the toolbar");
        point(InputEvent::MouseDown, strip);
        point(InputEvent::MouseMove, target);
        point(InputEvent::MouseUp, target);
        settle();
        if (bar.customization->isVisibleInToolbar(Item::home) ||
            !bar.customization->isVisibleInToolbar(Item::backForward) ||
            paletteLabel("Home").x < 0 || paletteLabel("Back/Forward").x >= 0)
            return fail("Toolbar reset failed to sync palette items");
        app.setViewport(834, 460);
        app.navigateActiveTab("");
        app.setDarkMode(false, true);
        settle();
        if (std::none_of(frame.glassOverlay.begin(), frame.glassOverlay.end(), [](const auto& g) {
            return g.menuSurface && g.shadowBlur > 20 && !g.darkMode;
        })) return fail("Customize Toolbar did not return to light glass");
        if (!idlePaletteIsFlat() || !capture("toolbar_light.png")) return fail("Light palette acquired glass");
        const Vec2 lightTarget{420, 208};
        // Reset restored the extension. Its palette copy is now inactive.
        if (bar.extensions.buttons.size() != 1) return fail("Reset did not restore the extension");
        point(InputEvent::MouseDown, bar.extensions.cell(0).center());
        point(InputEvent::MouseMove, lightTarget);
        settle();
        if (!roundControl(lightTarget, "Example Shield") || darkDragAt(lightTarget) || !capture("extension_light.png") ||
            !hasShield("extension_light.png", lightTarget)) return fail("Light drag lost extension artwork");
        escape();
        point(InputEvent::MouseDown, label("Home"));
        point(InputEvent::MouseMove, lightTarget);
        settle();
        const auto lightIcon = lightTarget - Vec2{0, 26};
        if (!glassAt(lightIcon, 32) || darkDragAt(lightIcon) || !capture("toolbar_light_drag.png"))
            return fail("Light palette drag lost its light material");
        app.setDarkMode(true, true);
        settle();
        if (!darkDragAt(lightIcon) || !capture("toolbar_dark_mode_drag.png"))
            return fail("Lifted palette button stayed light after switching to dark mode");
        escape();
        if (!idlePaletteIsFlat()) return fail("Cancelling a drag left glass on the palette");
        app.setDarkMode(false, true);
        settle();
        click(label("Done"));
        if (bar.customizing) return fail("Toolbar Done did not dismiss");

        app.setViewport(1200, 540);
        bar.newTab();
        bar.newTab();
        settle();
        const auto start = bar.tabRect(0).center();
        point(InputEvent::MouseDown, start);
        point(InputEvent::MouseMove, {start.x + 164, start.y});
        settle();
        if (!bar.dragging() || frame.glassOverlay.empty() || !capture("tab_reorder.png"))
            return fail("Tab reorder did not lift the full glass tab");
        auto cancel = InputEvent::signal(InputEvent::KeyDown);
        cancel.keyCode = KeyCode::Escape;
        app.onInput(cancel);
        app.tick(1.f / 60);
        if (bar.dragging() || !bar.isDropReflowActive()) return fail("Tab did not animate home on Escape");
        settle();
        if (bar.isDropReflowActive()) return fail("Cancelled reorder did not settle");

        app.setViewport(900, 1300);
        app.setSidebarOpen(false, true);
        bar.newTab();
        settle();
        auto mainText = [&](std::string_view text) {
            for (auto& t : frame.texts) if (t.tier == 0 && t.text == text) return Vec2{t.x, t.y};
            return Vec2{-1,-1};
        };
        if (mainText("Reading List").x >= 0) return fail("Empty Start Page showed Reading List samples");
        auto bannerText = [&](std::string_view text) {
            for (auto& t : frame.texts) if (t.tier == 1 && t.text == text && t.y > 50) return Vec2{t.x, t.y};
            return Vec2{-1,-1};
        };
        if (bannerText("Set as Default Browser").x >= 0)
            return fail("Default browser banner showed while already default");
        app.setDefaultBrowserForTesting(false);
        settle();
        const auto defaultBtn = bannerText("Set as Default Browser");
        const auto defaultClose = bannerText("sf:xmark");
        const bool hasBannerGlass = std::any_of(frame.glassMain.begin(), frame.glassMain.end(), [](const auto& g) {
            return g.shapeCount && g.shapes[0].cy > 60 && g.shapes[0].hx > 300;
        });
        const bool hasCtaGlass = std::any_of(frame.glassMain.begin(), frame.glassMain.end(), [](const auto& g) {
            return g.shapeCount && g.shapes[0].cy > 60 && g.tintColor.z > .8f && g.tintColor.w > .5f;
        });
        if (defaultBtn.x < 0 || bannerText("Safarium.").x < 0 || defaultClose.x < 0 ||
            !hasBannerGlass || !hasCtaGlass || !capture("default_browser_banner_light.png"))
            return fail("Default browser LiquidGlass banner did not render on Start Page");
        click(defaultClose);
        settle();
        if (bannerText("Set as Default Browser").x >= 0 || !app.settingsStore().data().dismissedDefaultBrowserBanner)
            return fail("Default browser banner close button did not dismiss");
        app.settingsStore().data().dismissedDefaultBrowserBanner = false;
        app.setDefaultBrowserForTesting(true);
        settle();
        {
            auto& prefs = app.settingsStore().data();
            auto& history = app.historyStore();
            history.recordVisit("https://books.example/one", "First");
            history.recordVisit("https://books.example/two", "Last");
            app.syncStoresToUi();
            const int home = bar.selected;
            if (home < 2) return fail("Recently Viewed needs two background tabs");
            auto& firstTab = bar.tabs[0];
            auto& secondTab = bar.tabs[1];
            const auto originalFirst = firstTab, originalSecond = secondTab;
            firstTab.address = secondTab.address = "https://www.books.example/open";
            firstTab.title = "First open tab";
            secondTab.title = "Second open tab";
            settle();
            auto tabsPill = mainText("2 Tabs");
            if (tabsPill.x < 0) return fail("Recently Viewed mixed live tabs and history or merged duplicate tabs");
            point(InputEvent::MouseDown, tabsPill);
            point(InputEvent::MouseUp, {tabsPill.x, tabsPill.y - 38});
            settle();
            if (!bar.tabs[home].address.empty() || label("First open tab").x >= 0)
                return fail("Releasing the tab count over its card activated it");
            click(tabsPill);
            if (mainText("First open tab").x < 0 || mainText("Second open tab").x < 0 ||
                mainText("Open All").x < 0 || !capture("recent-tabs.png"))
                return fail("Recently Viewed detail view did not open both matching tabs");
            // Check ... menu shows Open in Tab Group and Hide Topic
            Vec2 moreBtn{-1, -1};
            for (const auto& t : frame.texts)
                if (t.tier == 0 && t.text == "sf:ellipsis.circle") moreBtn = {t.x, t.y};
            if (moreBtn.x < 0) return fail("Missing more (...) button in Recently Viewed detail view");
            click(moreBtn);
            if (label("Open in Tab Group").x < 0 || label("Hide Topic").x < 0 || !capture("recent-tabs-menu.png"))
                return fail("Recently Viewed detail more menu missing Open in Tab Group or Hide Topic");
            escape(); // closes menu only
            if (label("Hide Topic").x >= 0 || mainText("First open tab").x < 0)
                return fail("First Escape did not close only the more menu");
            escape(); // pops detail view smoothly
            if (mainText("First open tab").x >= 0 || bar.selected != home)
                return fail("Escape did not return to Start Page overview");
            // Verify smooth mid-transition frame (reduced motion off)
            app.setReducedMotion(false);
            point(InputEvent::MouseDown, tabsPill);
            point(InputEvent::MouseUp, tabsPill);
            app.tick(0.06f);
            frame = {};
            app.buildDrawList(frame, renderer);
            if (!capture("recent-tabs-mid.png")) return fail("Failed to capture mid-transition frame");
            // Both overview ("Recently Viewed") and detail ("Open All") should cross-animate smoothly.
            float overviewAlpha = -1.f, detailAlpha = -1.f;
            for (const auto& t : frame.texts) {
                if (t.tier == 0 && t.text == "Recently Viewed") overviewAlpha = t.color.w;
                if (t.tier == 0 && t.text == "Open All") detailAlpha = t.color.w;
            }
            if (!(overviewAlpha > 0.05f && overviewAlpha < 0.95f && detailAlpha > 0.05f && detailAlpha < 0.95f))
                return fail("Start Page detail transition was abrupt instead of smoothly cross-animating");
            settle();
            click(mainText("Second open tab"));
            if (bar.selected != 1 || !bar.tabs[home].address.empty())
                return fail("Detail card did not switch to the live tab");
            app.selectTab(home);
            bar.tabs[1] = originalSecond;
            settle();
            if (mainText("1 Tab").x < 0) return fail("Live tab count did not change after navigation");
            // The address favorites panel only appears over a web tab.
            bar.tabs[1].address = "https://other.example/";
            app.setDarkMode(true, true);
            app.selectTab(1);
            settle();
            bar.focusAddress();
            settle();
            auto panelText = [&](std::string_view text) {
                for (const auto& t : frame.texts)
                    if (t.text == text && bar.addressPanel().contains({t.x, t.y}) && t.tier != 0)
                        return Vec2{t.x, t.y};
                return Vec2{-1, -1};
            };
            Vec2 addressPill = panelText("1 Tab");
            if (addressPill.x < 0) return fail("Missing Recently Viewed count in address panel");
            click(addressPill);
            if (panelText("First open tab").x < 0 || panelText("Open All").x < 0 || !capture("recent-address.png"))
                return fail("Address panel detail view did not open");
            escape(); // pops detail view inside address popover without closing popover
            if (!bar.editing() || panelText("1 Tab").x < 0)
                return fail("Escape in address detail view did not return to address popover overview");
            const Vec2 booksCard = panelText("books.example");
            if (booksCard.x < 0) return fail("Missing books.example card in address popover after Escape");
            click(booksCard);
            const Vec2 firstCardPt = panelText("First open tab");
            if (firstCardPt.x < 0) return fail("Clicking books.example card body did not open its detail view");
            click(firstCardPt);
            if (bar.selected != 0 || bar.editing())
                return fail("Address panel detail card did not switch to the live tab");
            app.setDarkMode(false, true);
            app.selectTab(home);
            bar.tabs[0] = originalFirst;
            bar.tabs[1] = originalSecond;
            settle();
            if (mainText("2 Pages").x < 0) return fail("History was labeled as live tabs");
            click(mainText("2 Pages"));
            if (mainText("First").x < 0 || mainText("Last").x < 0) return fail("Recent history detail lost a page");
            escape();
            for (int i = 0; i < 13; ++i)
                history.recordVisit("https://archive.example/" + std::to_string(i), "Archive " + std::to_string(i));
            app.syncStoresToUi();
            settle();
            if (mainText("13 Pages").x < 0) return fail("Recently Viewed capped the count at twelve");
            click(mainText("13 Pages"));
            if (mainText("Archive 0").x < 0 || mainText("Archive 12").x < 0) return fail("Recent detail list truncated history");
            click(mainText("Archive 0"));
            if (bar.tabs[home].address != "https://archive.example/0") return fail("Recent detail card picked the wrong page");
            app.navigateActiveTab("");
            history.clearSince(0);
            history.recordVisit("https://books.example/one", "First");
            history.recordVisit("https://books.example/two", "Last");
            app.syncStoresToUi();
            app.setViewport(900, 460);
            app.setEditPopoverOpen(true, true);
            settle();
            if (label("Drag to Reorder").y < 0 || label("Background Image").y >= 360)
                return fail("Short window clipped Start Page controls");
            app.setViewport(960, 720);
            settle();
            click(label("Background Image"));
            settle();
            if (label("Show in Suggestions").x < 0 || label("Frequently Visited").x < 0 ||
                mainText("Suggestions").x >= 0 || !capture("start-edit.png"))
                return fail("Incorrect default Start Page sources");
            click(label("Frequently Visited"));
            if (mainText("Suggestions").x < 0 || !prefs.showFrequentlyVisited)
                return fail("Frequently Visited did not populate Suggestions");
            click(label("Suggestions"));
            if (mainText("Suggestions").x >= 0 || !prefs.showFrequentlyVisited)
                return fail("Hiding Suggestions changed its sources");
            click(label("Suggestions"));
            app.setDarkMode(true, true);
            settle();
            if (!capture("start-edit-dark.png")) return fail("Missing dark Start Page Edit preview");
            app.setDarkMode(false, true);
            click(label("Background Image"));
            app.setViewport(900, 1300);
            settle();
            const auto original = prefs.startPageOrder;
            const auto from = label("Suggestions"), to = label("Favorites");
            point(InputEvent::MouseDown, from);
            point(InputEvent::MouseMove, to);
            app.tick(1.f / 120);
            app.buildDrawList(frame, renderer);
            if (std::abs(label("Suggestions").y - to.y) > 1 || label("Favorites").y <= to.y ||
                label("Favorites").y >= to.y + 26 || prefs.startPageOrder != original)
                return fail("Section pickup jumped or committed before release");
            escape();
            if (prefs.startPageOrder != original || std::abs(label("Suggestions").y - from.y) > 1)
                return fail("Escape did not restore the section order");
            point(InputEvent::MouseDown, from);
            point(InputEvent::MouseMove, to);
            point(InputEvent::MouseUp, label("Background Image"));
            settle();
            if (prefs.startPageOrder != original) return fail("Dropping outside the reorder area changed the order");
            point(InputEvent::MouseDown, from);
            point(InputEvent::MouseMove, to);
            app.onInput(InputEvent::signal(InputEvent::FocusLost));
            app.onInput(InputEvent::signal(InputEvent::FocusGained));
            settle();
            if (prefs.startPageOrder != original) return fail("Losing focus saved a partial reorder");
            app.setReducedMotion(true);
            app.setEditPopoverOpen(true, true);
            settle();
            point(InputEvent::MouseDown, from);
            point(InputEvent::MouseMove, to);
            app.buildDrawList(frame, renderer);
            if (std::abs(label("Favorites").y - to.y - 26) > 1) return fail("Reduce Motion left a partial reorder");
            point(InputEvent::MouseUp, to);
            app.setEditPopoverOpen(false, true);
            settle();
            if (prefs.startPageOrder.front() != start_page::Suggestions ||
                BrowserSettingsStore().data().startPageOrder != prefs.startPageOrder ||
                mainText("Suggestions").y >= mainText("Favorites").y || !capture("start-suggestions.png"))
                return fail("Drop did not reorder and save the page");
            // The same host is also a Recently Viewed card. Target the suggestion row.
            const float heading = mainText("Suggestions").y;
            Vec2 site{-1,-1};
            for (const auto& t : frame.texts) {
                if (t.tier == 0 && t.text == "books.example" && t.y > heading && t.y < heading + 72)
                    site = {t.x, t.y};
            }
            if (site.x < 0) return fail("Missing site in the Suggestions section");
            point(InputEvent::MouseDown, site);
            point(InputEvent::MouseUp, {site.x, site.y - 44});
            if (!bar.tabs[bar.selected].address.empty()) return fail("Cancelled suggestion press navigated");
            click(site);
            if (bar.tabs[bar.selected].address != "https://books.example/two") return fail("Suggestion opened the wrong page");
            bar.newTab();
            history.clearSince(0);
            app.syncStoresToUi();
            settle();
            if (mainText("Suggestions").x >= 0) return fail("Cleared history left a suggestion on the Start Page");
            app.setReducedMotion(false);
        }
        const std::string saved = "https://reading.example/notes";
        app.bookmarksStore().addBookmark("Second article", "https://news.example/story", "Reading List");
        app.bookmarksStore().addBookmark("Field notes", saved, "Reading List", "A summary of the saved article.");
        app.syncStoresToUi();
        settle();
        auto first = mainText("Field notes");
        auto second = mainText("Second article");
        if (first.x < 0 || first.x >= second.x || first.y != second.y ||
            mainText("Reading List").y < 0 || mainText("Reading List").y >= first.y ||
            std::abs(mainText("Privacy Report").y - first.y) < 95.f ||
            !capture("start_reading.png")) return fail("Start Page reading card layout or ordering failed");
        point(InputEvent::MouseDown, first);
        point(InputEvent::MouseUp, second);
        settle();
        if (mainText("Field notes").x < 0) return fail("Release on another reading card navigated");
        app.setViewport(834, 1300);
        app.setSidebarOpen(true, true);
        settle();
        if (mainText("Second article").y <= mainText("Field notes").y || !capture("start_reading_narrow.png"))
            return fail("Reading cards did not reflow in a narrow window");
        app.setSidebarOpen(false, true);
        app.setViewport(900, 1300);
        app.setEditPopoverOpen(true, true);
        settle();
        if (label("Reading List").x < 0 || !capture("start_reading_edit.png")) return fail("Missing Reading List toggle");
        click(label("Reading List"));
        if (mainText("Field notes").x >= 0 || app.settingsStore().data().showReadingListInStartPage)
            return fail("Reading List toggle did not hide cards");
        click(label("Reading List"));
        app.setEditPopoverOpen(false, true);
        settle();
        if (!app.settingsStore().data().showReadingListInStartPage || mainText("Field notes").x < 0)
            return fail("Reading List toggle did not restore saved cards");
        const auto header = mainText("Reading List");
        click({header.x + 690, header.y});
        if (!app.isSidebarOpen() || std::none_of(frame.texts.begin(), frame.texts.end(),
            [](const auto& t) { return t.text == "Unread"; })) return fail("Show All did not open Reading List");
        app.setSidebarOpen(false, true);
        settle();
        click(mainText("Field notes"));
        if (bar.tabs[bar.selected].address != saved) return fail("Reading card opened a different URL");
        return 0;
    });
    return rc == 0;
}

static int exerciseSegmentLenses(const fs::path& shots) {
    fs::create_directories(shots);
    for (bool privacy : {true, false}) {
        SafariumApp app(false);
        std::shared_ptr<SafariumApp> window;
        app.onOpenWindow = [&](std::shared_ptr<PlatformApp> child, WindowKind) {
            window = std::static_pointer_cast<SafariumApp>(child);
            window->recordedWindow.emplace();
            return true;
        };
        if (privacy) app.setPrivacySheetOpen(true);
        else {
            app.browserProfile()->profiles.createProfile("Work", "sf:briefcase.fill", 0, "Favorites");
            app.setSettingsTab(11);
            app.setSettingsSheetOpen(true);
        }
        if (!window) return 1;
        const int result = runHeadlessSession(*window, 2, [&](Renderer& renderer) {
            window->setViewport(880, 580);
            window->setReducedMotion(true);
            window->onInput(InputEvent::signal(InputEvent::FocusGained));
            auto draw = [&] {
                for (int i = 0; i < 12; ++i) window->tick(1.f / 60);
                DrawList frame;
                window->buildDrawList(frame, renderer);
                return frame;
            };
            const std::string name = privacy ? "Websites" : "General";
            Vec2 point{};
            for (const auto& text : draw().texts)
                if (text.text == name && text.y > 96) point = {text.x, text.y};
            if (point.x < 24 || point.y < 8 || point.x > 856 || point.y > 572) return 1;
            auto down = InputEvent::signal(InputEvent::MouseDown);
            down.x = point.x; down.y = point.y;
            window->onInput(down);
            auto held = draw();
            renderer.resize(1760, 1160, 2);
            auto capture = [&](const char* suffix) -> Image {
                const auto path = shots / (name + suffix);
                if (!renderer.captureNextFrameToPNG(path.string()) || !renderer.renderImmediate(held, true)) return {};
                return loadImageFile(path);
            };
            const auto glass = capture("-lens.png");
            // Neutralize only the lens optics. The label must change even away from the rim.
            for (auto* layer : {&held.glassTopLens, &held.glassOverlay})
                for (auto& cmd : *layer) if (cmd.lensContentScale > 0) cmd.lensContentScale = 1.f;
            const auto neutral = capture("-neutral.png");
            if (!glass || !neutral || glass.width() != 1760 || glass.height() != 1160 ||
                neutral.width() != glass.width() || neutral.height() != glass.height()) return 1;
            const auto a = glass.pixels(), b = neutral.pixels();
            int changed = 0;
            for (int y = int(point.y * 2) - 13; y < int(point.y * 2) + 13; ++y)
                for (int x = int(point.x * 2) - 44; x < int(point.x * 2) + 44; ++x) {
                    const auto i = (y * glass.width() + x) * 4;
                    if (std::abs(int(a[i]) - int(b[i])) > 12) ++changed;
                }
            std::cerr << name << " label pixels refracted: " << changed << '\n';
            if (changed < 40) return 1;
            auto move = InputEvent::signal(InputEvent::MouseMove);
            move.x = point.x + (privacy ? 52.5f : 43.f);
            move.y = point.y;
            window->onInput(move);
            held = draw();
            const auto lens = std::find_if(held.glassOverlay.begin(), held.glassOverlay.end(), [&](const auto& cmd) {
                return cmd.lensContentScale > 0 && cmd.lensContentScale != 1.f && cmd.shapeCount == 1 &&
                       std::abs(cmd.shapes[0].cx - move.x) < 1.f && std::abs(cmd.shapes[0].cy - move.y) < 1.f;
            });
            if (lens == held.glassOverlay.end() || !capture("-drag.png")) return 1;
            move.type = InputEvent::MouseUp;
            window->onInput(move);
            return 0;
        });
        if (result) return result;
    }
    return 0;
}

static int exerciseSettingsPreviews(const fs::path& dir, const fs::path& shots) {
    SafariumApp app(false);
    const auto work = app.browserProfile()->profiles.createProfile("Work", "sf:briefcase.fill", 0, "Favorites");
    fs::create_directories(dir / "fixture/_locales/en");
    std::ofstream(dir / "fixture/manifest.json") << R"({"name":"Password Manager","version":"2.1","manifest_version":3,
        "author":"Example","host_permissions":["<all_urls>"],
        "description":"At home, at work, or on the go, keep all your passwords, passkeys, and sensitive information together.",
        "commands":{"_execute_action":{"description":"__MSG_commandOpenPopup__","suggested_key":{"mac":"Shift+Command+Y","default":"Ctrl+Shift+Y"}},
        "autofill-login":{"description":"__MSG_missing__","suggested_key":{"mac":"Shift+Command+L","default":"Ctrl+Shift+L"}},
        "card":{"description":"Autofill the last used card for the current website"},
        "identity":{"description":"Autofill the last used identity for the current website"}}})";
    std::ofstream(dir / "fixture/_locales/en/messages.json") << R"({"commandOpenPopup":{"message":"Open extension popup"}})";
    if (!app.extensionStore().registerInstalled(std::string(32, 'a'), (dir / "fixture").string())) return 1;
    DescribedExtensionDraft draft(DescribedExtension{"Universal Video Looper",
        "Automatically loop videos on any website with an option to toggle on or off.", {"*"}, {
            {"manifest.json", R"({"manifest_version":3,"name":"Fixture","version":"1.0","action":{"default_popup":"popup.html"},"content_scripts":[{"matches":["<all_urls>"],"css":["style.css"]}]})"},
            {"popup.html", "<!doctype html><title>Video Looper</title>"},
            {"style.css", "body { color: inherit; }"}
        }});
    draft.allowedSites = {"*"};
    if (!DescribedExtensionInstallation::write(draft, dir / "described") ||
        !app.extensionStore().registerInstalled(std::string(32, 'b'), (dir / "described").string())) return 1;
    std::shared_ptr<SafariumApp> prefs;
    app.onOpenWindow = [&](std::shared_ptr<PlatformApp> child, WindowKind) {
        prefs = std::static_pointer_cast<SafariumApp>(child);
        prefs->recordedWindow.emplace();
        return true;
    };
    app.setSettingsTab(11);
    app.setSettingsSheetOpen(true);
    if (!prefs) return 1;
    if (!shots.empty()) fs::create_directories(shots);
    return runHeadlessSession(*prefs, 2, [&](Renderer& renderer) {
        prefs->setReducedMotion(true);
        prefs->onInput(InputEvent::signal(InputEvent::FocusGained));
        auto fail = [](const char* message) { std::cerr << message << '\n'; return 1; };
        auto draw = [&](int height) {
            prefs->setViewport(880, height);
            for (int i = 0; i < 12; ++i) prefs->tick(1.f / 60);
            DrawList frame;
            prefs->buildDrawList(frame, renderer);
            return frame;
        };
        auto capture = [&](const DrawList& dl, const char* name) {
            if (shots.empty()) return true;
            renderer.resize(int(dl.backdrop.viewportW * 2), int(dl.backdrop.viewportH * 2), 2);
            return renderer.captureNextFrameToPNG((shots / name).string()) && renderer.renderImmediate(dl, true);
        };
        auto label = [](const DrawList& dl, const std::string& name) {
            for (auto& t : dl.texts) if (t.text == name) return Vec2{t.x, t.y};
            return Vec2{-1, -1};
        };
        auto click = [&](Vec2 point) {
            for (auto type : {InputEvent::MouseDown, InputEvent::MouseUp}) {
                auto ev = InputEvent::signal(type);
                ev.x = point.x; ev.y = point.y;
                prefs->onInput(ev);
            }
        };
        click(label(draw(542), "Work"));
        click(label(draw(542), "sf:ellipsis"));
        auto picker = draw(542);
        auto none = label(picker, "No Symbol");
        if (none.y <= 0 || none.y + 26 > 542 || !capture(picker, "symbols.png"))
            return fail("Profile picker did not fit in the settings window");
        click(none);
        if (!app.browserProfile()->profiles.find(work)->symbol.empty()) return fail("No Symbol was not clickable");
        prefs->setSettingsTab(4);
        prefs->setDarkMode(false, true);
        auto scrollDetails = [&](float delta) {
            auto ev = InputEvent::signal(InputEvent::Scroll);
            ev.x = 540; ev.y = 420; ev.dy = delta;
            prefs->onInput(ev);
            for (int i = 0; i < 90; ++i) prefs->tick(1.f / 60);
            return draw(616);
        };
        auto extensions = draw(616);
        const auto uninstall = label(extensions, "Uninstall");
        if (uninstall.x < 0 || label(extensions, "2.1 from Example").x < 0 ||
            label(extensions, "Manage Profiles…").x < 0 || label(extensions, "Allow in Private Browsing").x < 0 ||
            label(extensions, "Permissions:").y <= label(extensions, "Private Browsing:").y ||
            !capture(extensions, "installed.png")) return fail("Missing installed extension header or sections");
        auto commands = scrollDetails(-600);
        if (label(commands, "Open extension popup").x < 0 || label(commands, "Autofill login").x < 0 ||
            label(commands, "Autofill the last used identity for the current website").x < 0 ||
            label(commands, "Edit Websites…").y >= label(extensions, "Edit Websites…").y ||
            label(commands, "Uninstall").y != uninstall.y || label(commands, "Restore Default Shortcuts").y <= label(commands, "Autofill login").y ||
            label(commands, "Restore Default Shortcuts").y > 570 ||
            !capture(commands, "shortcuts.png")) return fail("Missing commands or incorrect extension scroll bounds");
        app.browserProfile()->settingsOpenHosts = {"example.test", "another.test"};
        click(label(commands, "Edit Websites…"));
        auto websites = draw(552);
        if (prefs->settingsTab() != 3 || label(websites, "Password Manager").y < 110 ||
            label(websites, "Currently Open Websites").x < 0 || label(websites, "example.test").x < 0 ||
            label(websites, "For other websites:").x < 0 || !capture(websites, "websites.png"))
            return fail("Edit Websites did not reveal the selected extension and open websites");
        click(label(websites, "Camera"));
        auto camera = draw(552);
        if (label(camera, "When visiting other websites:").x < 0 || label(camera, "For other websites:").x >= 0)
            return fail("Could not return to general permissions");
        prefs->setSettingsTab(4);
        commands = draw(616);
        click(label(commands, draft.plan.name));
        auto described = draw(616);
        if (label(described, "Edit").x < 0 || label(described, "Delete").x < 0 ||
            label(described, "Uninstall").x >= 0 || label(described, "Clear Storage…").x >= 0 ||
            std::none_of(described.texts.begin(), described.texts.end(), [](const auto& t) { return t.text.starts_with("Created on "); }) ||
            label(described, "Profiles:").y <= label(described, "Edit").y)
            return fail("Described extension did not reset scroll or switch header");
        auto access = scrollDetails(-600);
        if (label(access, "Shortcuts").x < 0 || label(access, "Edit").y != label(described, "Edit").y ||
            !capture(access, "described.png")) return fail("Missing described extension permissions or shortcut");
        prefs->setDarkMode(true, true);
        if (!capture(draw(616), "described-dark.png")) return fail("Could not render extension details in dark mode");
        prefs->setDarkMode(false, true);
        click(label(access, "Edit Websites…"));
        if (prefs->settingsTab() != 3 || label(draw(552), "For other websites:").x < 0)
            return fail("Described extension opened its editor instead of Websites");
        prefs->setSettingsTab(4);
        draw(616);
        auto top = scrollDetails(600);
        click(label(top, "Manage Profiles…"));
        if (prefs->settingsTab() != 11) return fail("Manage Profiles did not open Profiles settings");
        prefs->setSettingsTab(6);
        const int tabsHeight = int(prefs->recordedWindow->height);
        auto tabs = draw(tabsHeight);
        for (const char* title : {"Separate", "Compact", "Vertical", "Navigation:", "Always show website titles in tabs"})
            if (label(tabs, title).x < 0) return fail("Missing tab layout or navigation setting");
        if (label(tabs, "Use Liquid Glass for the toolbar").x >= 0)
            return fail("Retired toolbar preference still visible");
        const auto titles = label(tabs, "Always show website titles in tabs");
        const auto nav = label(tabs, "Navigation:");
        if (nav.y <= titles.y || nav.y - titles.y > 52)
            return fail("Unexpected gap before Navigation in Tabs settings");
        if (!capture(tabs, "tabs.png")) return fail("Could not capture Tabs preferences");
        auto pointer = [&](auto type, Vec2 at) {
            auto event = InputEvent::signal(type);
            event.x = at.x;
            event.y = at.y;
            prefs->onInput(event);
        };
        const bool original = app.settingsStore().data().alwaysShowTabTitles;
        pointer(InputEvent::MouseMove, titles);
        pointer(InputEvent::MouseDown, titles);
        if (!capture(draw(tabsHeight), "tabs-pressed.png")) return fail("Could not capture title checkbox press");
        pointer(InputEvent::MouseMove, {100, titles.y});
        pointer(InputEvent::MouseUp, {100, titles.y});
        for (auto stop : {InputEvent::Cancel, InputEvent::FocusLost}) {
            pointer(InputEvent::MouseDown, titles);
            pointer(stop, titles);
            pointer(InputEvent::MouseUp, titles);
            prefs->onInput(InputEvent::signal(InputEvent::FocusGained));
        }
        if (app.settingsStore().data().alwaysShowTabTitles != original)
            return fail("Cancelled press changed title visibility");
        click(titles);
        if (app.settingsStore().data().alwaysShowTabTitles == original)
            return fail("Title checkbox did not toggle");
        click(titles);
        prefs->setDarkMode(true, true);
        if (!capture(draw(tabsHeight), "tabs-dark.png")) return fail("Could not render dark Tabs settings");
        prefs->setSettingsTab(1);
        prefs->setDarkMode(false, true);
        auto search = draw(414);
        if (label(search, "Suggestion layout:").y < 0 || !capture(search, "search.png"))
            return fail("Search pane is missing the layout picker");
        click(label(search, "Default"));
        auto menu = draw(414);
        auto goldenGate = label(menu, "GoldenGate");
        if (goldenGate.y < 0) return fail("Layout popup did not open");
        click(goldenGate);
        if (!app.settingsStore().data().goldenGateSuggestionLayout || !BrowserSettingsStore().data().goldenGateSuggestionLayout)
            return fail("GoldenGate suggestion layout did not persist");
        prefs->setDarkMode(true, true);
        if (!capture(draw(414), "search-dark.png")) return fail("Cannot capture dark Search settings");

        // Reproduce a title-only prefix and a second, lower-ranked history result.
        SafariumApp browser(false);
        browser.setViewport(1076, 800);
        browser.onInput(InputEvent::signal(InputEvent::FocusGained));
        browser.historyStore().recordVisit("https://example.org/notes", "Notes about Desk");
        browser.historyStore().recordVisit("https://hub.example/team", "Desk (Team) / Hub");
        for (auto query : {"desk hub", "desktop", "desks", "desk plans", "desk setup"})
            browser.browserProfile()->suggestionUsage.recordSearchSelection("desk", query, false);
        browser.browserProfile()->suggestionUsage.recordURLSelection("desk", "https://hub.example/team", "Desk (Team) / Hub", false);
        auto& bar = browser.toolbar();
        bar.focusAddress();
        const auto emptyWidth = bar.addressPanel().w;
        auto type = InputEvent::signal(InputEvent::KeyDown);
        type.text = "desk";
        browser.onInput(type);
        auto render = [&](SafariumApp& window) {
            for (int i = 0; i < 30; ++i) window.tick(1.f / 60);
            DrawList frame;
            window.buildDrawList(frame, renderer);
            return frame;
        };
        for (bool dark : {false, true}) {
            browser.setDarkMode(dark, true);
            auto frame = render(browser);
            const auto box = bar.addressPanel();
            const auto title = label(frame, "Desk (Team) / Hub");
            if (!capture(frame, dark ? "suggestions-dark.png" : "suggestions.png") ||
                box.w != 438 || box.h != 408 || std::abs(title.x - box.x - 56) > .1f ||
                std::abs(title.y - box.y - 21) > .1f || label(frame, "Bookmarks and History").y < 0 ||
                bar.addressEditorText() != "desk (Team) / Hub" || bar.addressSelectionStart() != 4 ||
                bar.addressCompletion.suffix != " — hub.example/team")
                return fail("Incorrect GoldenGate suggestion sizing, grouping or title completion");
        }
        browser.setViewport(Metrics::kWindowMinW, Metrics::kWindowMinH);
        render(browser);
        auto arrow = InputEvent::signal(InputEvent::KeyDown);
        arrow.keyCode = KeyCode::DownArrow;
        for (int i = 0; i < 7; ++i) browser.onInput(arrow);
        render(browser);
        if (bar.addressPanel().bottom() > Metrics::kWindowMinH - 12 || bar.addressPanelScrollY() < 1)
            return fail("Short suggestion list did not scroll to the last result");
        arrow.keyCode = KeyCode::Escape;
        browser.onInput(arrow);
        browser.setViewport(1076, 800);
        // Fill the learned-search quota. Hidden rows must leave space for history.
        for (auto query : {"desk notes", "desk news", "desk schedule"})
            browser.browserProfile()->suggestionUsage.recordSearchSelection("desk", query, false);
        browser.settingsStore().data().includeSearchSuggestions = false;
        bar.focusAddress();
        browser.onInput(type);
        const auto local = render(browser);
        if (label(local, "Notes about Desk").y < 0 || label(local, "Google Suggestions").y >= 0)
            return fail("Hidden search suggestions displaced visible history");
        browser.onInput(arrow);
        browser.settingsStore().data().includeSearchSuggestions = true;
        bar.focusAddress();
        if (bar.addressPanel().w != emptyWidth) return fail("New layout resized the Favorites panel");
        type.text = "quartz";
        browser.onInput(type);
        for (bool dark : {false, true}) {
            browser.setDarkMode(dark, true);
            const auto frame = render(browser);
            const auto panel = bar.addressPanel();
            if (!capture(frame, dark ? "goldengate-single-dark.png" : "goldengate-single.png") ||
                panel.h != 76 || std::abs(label(frame, "Google Suggestions").y - panel.y - 14) > .1f ||
                std::none_of(frame.texts.begin(), frame.texts.end(), [&](const auto& t) {
                    return t.tier == 2 && t.text == "quartz" && std::abs(t.y - panel.y - 48) < .1f;
                }))
                return fail("First GoldenGate section reserved space for a preceding row");
        }
        browser.onInput(arrow);
        bar.focusAddress();
        browser.settingsStore().data().goldenGateSuggestionLayout = false;
        browser.onInput(type);
        if (bar.addressPanel().w != emptyWidth) return fail("Default suggestion width changed");

        SafariumApp privateWindow(true);
        privateWindow.onInput(InputEvent::signal(InputEvent::FocusGained));
        for (int width : {1200, int(Metrics::kWindowMinW)}) {
            privateWindow.setViewport(width, 800);
            privateWindow.setSidebarOpen(width < 1200, true);
            const auto frame = render(privateWindow);
            const auto heading = label(frame, "Private Browsing");
            const auto lastLine = std::find_if(frame.texts.begin(), frame.texts.end(),
                [](const auto& t) { return t.text.ends_with("information."); });
            if (!capture(frame, width == 1200 ? "private.png" : "private-narrow.png") ||
                lastLine == frame.texts.end() || lastLine->y >= label(frame, "Favorites").y - 24 ||
                std::none_of(frame.backdropRects.begin(), frame.backdropRects.end(), [&](const auto& r) {
                    return r.fillColor == Vec4::hex(0x343434) && r.y < heading.y && r.y + r.h > lastLine->y + 8;
                })) return fail("Private Browsing card did not fit the complete notice");
        }
        privateWindow.setViewport(1200, 800);
        privateWindow.setSidebarOpen(false, true);
        privateWindow.onInput(InputEvent::signal(InputEvent::FocusLost));
        const auto inactive = render(privateWindow);
        const auto prompt = label(inactive, "Search or enter website name");
        if (std::abs(prompt.y - 25.5f) > 1 || !capture(inactive, "address-prompt.png"))
            return fail("Inactive private address prompt is missing or misaligned");

        for (auto mode : {"compact", "separate", "vertical"}) {
            BrowserToolbar field;
            field.tabLayout = mode;
            field.privateMode = true;
            field.tabs = {{"Start Page", ""}};
            field.layout(1200, 800);
            for (bool focused : {false, true}) {
                field.input(InputEvent::signal(focused ? InputEvent::FocusGained : InputEvent::FocusLost));
                if (focused) field.focusAddress();
                for (int i = 0; i < 40; ++i) field.tick(1.f / 60);
                ElementContext appearance{};
                appearance.vpW = 1200;
                appearance.vpH = 800;
                DrawList frame;
                frame.backdrop.viewportW = 1200;
                frame.backdrop.viewportH = appearance.vpH;
                field.draw(appearance, frame, renderer);
                if (std::none_of(frame.texts.begin(), frame.texts.end(), [&](const auto& t) {
                    return t.text == "Search or enter website name" && t.weight == FontWeight::Semibold &&
                           t.sizePt == 13 && std::abs(renderer.measureTextWidth(t.text, t.sizePt, t.weight) * t.drawScale -
                               renderer.measureTextWidth(t.text, 13, FontWeight::Regular)) < .1f;
                })) return fail("Unexpected address placeholder font or width");
            }
        }

        DownloadPopover downloads;
        for (auto name : {"Notes.txt", "Example.pdf"}) {
            DownloadPopover::Entry entry;
            entry.name = name;
            entry.path = (dir / name).string();
            entry.detail = "124 KB";
            downloads.entries.push_back(entry);
        }
        downloads.toggle();
        downloads.layout({350, 36}, 700, 350);
        ElementContext ctx{};
        ctx.vpW = 700;
        ctx.vpH = 350;
        int exports = 0;
        downloads.onDragFiles = [&](const auto&, const auto&) { ++exports; return true; };
        auto downloadFrame = [&](int frames) {
            for (int i = 0; i < frames; ++i) downloads.tick(1.f / 60, ctx.reducedMotion);
            DrawList frame;
            frame.backdrop.viewportW = ctx.vpW;
            frame.backdrop.viewportH = ctx.vpH;
            downloads.draw(ctx, frame, renderer);
            return frame;
        };
        downloadFrame(60);
        const auto box = downloads.bounds();
        auto dragEvent = [&](InputEvent::Type type, float dx, float dy) {
            auto event = InputEvent::signal(type);
            event.x = box.center().x + dx;
            event.y = box.y + 72 + dy;
            if (type == InputEvent::KeyDown) event.keyCode = KeyCode::Escape;
            downloads.input(event);
        };
        dragEvent(InputEvent::MouseDown, 0, 0);
        auto rest = downloadFrame(1);
        const auto home = label(rest, "Notes.txt");
        dragEvent(InputEvent::MouseMove, 85, 40);
        auto held = downloadFrame(18);
        auto lifted = label(held, "Notes.txt");
        if (exports || !downloads.isOpen() || std::abs(lifted.x - home.x - 85) > 5 ||
            std::abs(lifted.y - home.y - 40) > 2 ||
            std::none_of(held.uiOverlayRects.begin(), held.uiOverlayRects.end(), [&](const auto& r) {
                return r.w > box.w - 20 && r.h > 52 && r.radius > 13 && std::abs(r.x + r.w / 2 - box.center().x - 85) < 1;
            }) || !capture(held, "download-lift.png")) return fail("Download did not lift as a complete selected row");
        dragEvent(InputEvent::MouseUp, 85, 40);
        auto returning = downloadFrame(3);
        float mid = label(returning, "Notes.txt").x;
        if (mid <= home.x || mid >= lifted.x || !capture(returning, "download-return.png"))
            return fail("Download row jumped on release");
        dragEvent(InputEvent::MouseDown, 0, 0);
        dragEvent(InputEvent::MouseMove, 15, 2);
        dragEvent(InputEvent::KeyDown, 0, 0);
        dragEvent(InputEvent::MouseMove, -box.w, 0);
        if (exports || !downloads.isOpen() || std::abs(label(downloadFrame(60), "Notes.txt").x - home.x) > .1f)
            return fail("Escape did not return the lifted row");
        ctx.darkMode = ctx.reducedMotion = true;
        dragEvent(InputEvent::MouseDown, 0, 0);
        dragEvent(InputEvent::MouseMove, -105, 25);
        auto reduced = downloadFrame(1);
        if (exports || std::abs(label(reduced, "Notes.txt").x - home.x + 107) > .1f ||
            !capture(reduced, "download-reduced.png")) return fail("Reduced motion lost the dragged row");
        dragEvent(InputEvent::MouseMove, -box.w / 2 - 1, 25);
        if (exports != 1 || downloads.isOpen()) return fail("Panel exit did not hand off the file");

        // Resizing the child window can briefly stretch its previous frame
        // even when the rendered Downloads bounds are identical.
        downloads.toggle();
        downloads.layout({665, 46}, ctx.vpW, ctx.vpH);
        ctx.darkMode = ctx.reducedMotion = false;
        auto detachedFrame = [&](int frames) {
            for (int i = 0; i < frames; ++i) downloads.tick(1.f / 60, ctx.reducedMotion);
            DrawList parent, popup;
            parent.popupTarget = &popup;
            parent.popupRoom = 480;
            downloads.draw(ctx, parent, renderer);
            popup.backdrop.viewportW = 1100;
            popup.backdrop.viewportH = ctx.vpH;
            return popup;
        };
        const auto initialPopup = detachedFrame(60);
        const auto initialArea = initialPopup.popupFrame;
        const auto anchor = downloads.bounds();
        const auto second = label(initialPopup, "Example.pdf");
        auto atSecond = [&](InputEvent::Type type, float dx, float dy) {
            auto event = InputEvent::signal(type);
            event.x = anchor.center().x + dx;
            event.y = anchor.y + 124 + dy;
            downloads.input(event);
        };
        auto anchored = [&](const DrawList& popup) {
            return initialArea.w > 0 && popup.popupFrame.y >= 0 &&
                   popup.popupFrame.x == initialArea.x && popup.popupFrame.w == initialArea.w &&
                   popup.popupFrame.y == initialArea.y && popup.popupFrame.h == initialArea.h &&
                   label(popup, "Downloads").x == label(initialPopup, "Downloads").x &&
                   label(popup, "Downloads").y == label(initialPopup, "Downloads").y &&
                   label(popup, "Notes.txt").y == label(initialPopup, "Notes.txt").y;
        };
        atSecond(InputEvent::MouseDown, 0, 0);
        atSecond(InputEvent::MouseMove, -110, -55);
        if (!anchored(detachedFrame(1))) return fail("Detached Downloads shifted during pickup");
        const auto drag = detachedFrame(20);
        if (!anchored(drag) || std::abs(label(drag, "Example.pdf").y - second.y + 55) > 1 ||
            !capture(drag, "downloads-detached.png")) return fail("Detached drag lost the cursor");
        atSecond(InputEvent::MouseUp, -110, -55);
        if (!anchored(detachedFrame(3)) || !anchored(detachedFrame(60)) || exports != 1)
            return fail("Detached Downloads jumped on release");
        atSecond(InputEvent::MouseDown, 0, 0);
        atSecond(InputEvent::MouseMove, 100, -20);
        if (!anchored(detachedFrame(4))) return fail("Rightward drag resized the child panel");
        dragEvent(InputEvent::KeyDown, 0, 0);
        if (!anchored(detachedFrame(1)) || !anchored(detachedFrame(60)) || !downloads.isOpen() || exports != 1)
            return fail("Cancelling a drag moved or closed the child panel");
        ctx.reducedMotion = true;
        atSecond(InputEvent::MouseDown, 0, 0);
        atSecond(InputEvent::MouseMove, 65, -38);
        if (!anchored(detachedFrame(1))) return fail("Reduced motion moved the child panel");
        atSecond(InputEvent::MouseMove, -anchor.w / 2 - 1, 0);
        if (exports != 2 || downloads.isOpen()) return fail("Detached drag failed at the panel edge");
#ifdef __APPLE__
        if (!safarium::macVerifyNowPlayingArtworkReplacement())
            return fail("Now Playing fallback kept the Chromium logo");
#endif
        // A profile name can fill the pill, the settings list and the
        // Favorites column very differently. Keep each control's space.
        auto& profiles = app.browserProfile()->profiles;
        const std::string fullName = "Product Engineering Planning and Research Group";
        const auto product = profiles.createProfile(fullName, "sf:briefcase.fill", 0x487acf, "Favorites");
        const auto empty = profiles.createProfile("International Design and Development Committee",
                                                  "sf:briefcase.fill", 0x487acf, "Empty");
        const std::string unbroken = "WORLDWIDEWEBMOBILEWINDOWSWORKSPACEMANAGEMENT";
        const auto longId = profiles.createProfile(unbroken, "sf:briefcase.fill", 0x487acf, "Favorites");
        if (product.empty() || empty.empty() || longId.empty()) return fail("Could not create long profile names");
        auto fits = [&](const DrawList& list, const char* prefix, const char* suffix, float width) {
            return std::any_of(list.texts.begin(), list.texts.end(), [&](const auto& t) {
                return t.text.starts_with(prefix) && t.text.ends_with(suffix) &&
                       renderer.measureTextWidth(t.text, t.sizePt, t.weight) <= width;
            });
        };
        app.onInput(InputEvent::signal(InputEvent::FocusGained));
        auto startFor = [&](const std::string& id, float width) {
            app.setActiveProfile(id);
            app.syncStoresToUi();
            app.onInput(InputEvent::signal(InputEvent::Cancel));
            app.setViewport(width, 520);
            app.setSidebarOpen(width == Metrics::kWindowMinW, true);
            render(app);
            return render(app);
        };
        constexpr float column = Metrics::kWindowMinW - Metrics::kSidebarWidth - 48.f;
        const auto narrow = startFor(product, Metrics::kWindowMinW);
        if (label(narrow, "Show All").x < 0 || !fits(narrow, "Product", "… - Favorites", column - 84.f) ||
            !capture(narrow, "profile-favorites.png"))
            return fail("Long profile name crowded the Favorites toggle");
        if (!fits(narrow, "Product", "…", 108.f)) return fail("Profile pill cut off its label");
        const auto wide = startFor(product, 1200);
        if (label(wide, fullName + " - Favorites").x < 0 ||
            !profiles.find(product) || profiles.find(product)->name != fullName)
            return fail("Fitting the profile changed a full-width heading or the saved name");
        const auto emptyFavorites = startFor(empty, Metrics::kWindowMinW);
        if (!fits(emptyFavorites, "Drag here to add to “International", "…” Favorites.", column) ||
            !capture(emptyFavorites, "profile-empty.png"))
            return fail("Empty Favorites prompt ran outside the column");
        prefs->setSettingsTab(11);
        const auto names = draw(630);
        if (!fits(names, "Product", "…", 160.f) || !capture(names, "profile-list.png"))
            return fail("Settings clipped the profile name at the edge of the list");
        for (const auto& t : names.texts)
            if (t.text.starts_with("WORLDWIDE")) click({t.x, t.y});
        const auto selected = draw(630);
        for (const auto& t : selected.texts)
            if (t.text == "Extensions" && t.y > 100) click({t.x, t.y});
        const auto detail = draw(630);
        if (!fits(detail, "Choose which extensions", "…\":", 584.f))
            return fail("A long profile name overflowed the Extensions heading");
        click(label(detail, "sf:minus"));
        draw(630); // The sheet starts opening on its first draw.
        const auto confirm = render(*prefs);
        std::string quoted;
        for (const auto& t : confirm.texts) {
            if (quoted.empty() && !t.text.starts_with("“WORLDWIDE")) continue;
            if (renderer.measureTextWidth(t.text, t.sizePt, t.weight) > 220.f)
                return fail("An unbroken profile name escaped the deletion dialog");
            quoted += t.text;
            if (quoted.ends_with("”?")) break;
        }
        if (quoted != "“" + unbroken + "”?" || !capture(confirm, "profile-delete.png"))
            return fail("The deletion dialog did not show the full profile name");
        click(label(confirm, "Cancel"));
        if (label(render(*prefs), "Delete Profile").x >= 0 || !profiles.find(longId))
            return fail("Cancel did not leave the profile intact");
        return renderTabPreviews(app, renderer, shots.empty() ? dir : shots) ? 0 : 1;
    });
}

int exerciseMacWindowButtons(SafariumApp& app);
int runMacActivationPeer();
int exerciseMacActivationClicks(SafariumApp& app, const std::string& url);
int exerciseMacContextMenu(SafariumApp& app, const std::string& url);
int exerciseMacSidebarSync(SafariumApp& app, const std::string& darkPageUrl, const std::string& dumpDir);
int exerciseMacWindowOpacity(SafariumApp& app, const std::string& lightPageUrl, const std::string& darkPageUrl, const std::string& dumpDir);
int exerciseMacFullscreenInteraction(SafariumApp& app);

#ifdef __APPLE__
static int exerciseMacForceLookUpCaret(SafariumApp& app, const fs::path& dir, Renderer& renderer) {
    auto fail = [](const char* msg) { std::cerr << "[LOOKUP CARET FAIL] " << msg << '\n'; return 1; };
    const fs::path htmlPath = dir / "editable-text.html";
    std::ofstream(htmlPath) <<
        "<!doctype html><html><body style='margin:0;padding:40px;font:16px sans-serif'>"
        "<div id='editor' contenteditable='true' style='padding:12px;border:1px solid #888;width:360px'>"
        "<p><span id='t'>unforgettable</span></p></div>"
        "</body></html>";

    app.navigateActiveTab("file://" + htmlPath.string());

    auto pump = [&](int ms) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            WebEngine::shared().pumpMessageLoop();
            app.tick(1.f / 60.f);
            DrawList frame;
            app.buildDrawList(frame, renderer);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
    };
    auto evalJson = [&](const std::string& expr) -> Json {
        bool done = false;
        Json out;
        Json args = Json::object();
        args["expression"] = Json(expr);
        args["returnByValue"] = Json(true);
        app.activeWebSlotForTesting().tab->requestPageInfo("Runtime.evaluate", args, [&](Json resp) {
            out = resp.get("result").get("value");
            done = true;
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (!done && std::chrono::steady_clock::now() < deadline) {
            WebEngine::shared().pumpMessageLoop();
            app.tick(1.f / 60.f);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return out;
    };

    const auto loadDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    while (std::chrono::steady_clock::now() < loadDeadline) {
        pump(30);
        if (!app.isActiveWebLoading() && app.activeWebSlotForTesting().tab) {
            Json ready = evalJson("document.getElementById('t') ? document.getElementById('t').getBoundingClientRect().width : 0");
            if (ready.asDouble(0.0) > 10.0) break;
        }
    }

    // Measure midpoint of the text node inside the contenteditable comment box.
    Json rect = evalJson(
        "(() => { const r = document.getElementById('t').getBoundingClientRect();"
        " return { x: r.left + r.width * 0.45, y: r.top + r.height * 0.5, dpr: devicePixelRatio }; })()");
    if (!rect.isObject() || rect.get("x").asDouble(0) <= 0) return fail("Failed to measure contenteditable text");
    const lg::Rect web = app.webBoundsForTesting();
    const float winX = web.x + float(rect.get("x").asDouble());
    const float winY = web.y + float(rect.get("y").asDouble());

    // Simulate a normal trackpad click: mouseDown + mouseUp at (winX, winY) AND
    // Force Touch recognizer's immediateActionRecognizerWillPrepare callback.
    auto sendClick = [&](float x, float y) {
        InputEvent down = InputEvent::signal(InputEvent::MouseDown);
        down.x = x; down.y = y; down.clickCount = 1;
        app.onInput(down);
        InputEvent up = InputEvent::signal(InputEvent::MouseUp);
        up.x = x; up.y = y; up.clickCount = 1;
        app.onInput(up);
    };
    sendClick(winX, winY);
    pump(60);

    // Confirm click placed a collapsed caret inside the text node before Force Touch prepare runs.
    Json before = evalJson(
        "(() => { const s = window.getSelection(); const t = document.getElementById('t').firstChild;"
        " return { ranges: s ? s.rangeCount : -1, collapsed: s ? s.isCollapsed : false,"
        " sameNode: s && s.anchorNode === t, offset: s ? s.anchorOffset : -1 }; })()");
    if (before.get("ranges").asInt(0) != 1 || !before.get("collapsed").asBool(false) ||
        !before.get("sameNode").asBool(false) || before.get("offset").asInt(-1) <= 0 ||
        before.get("offset").asInt(-1) >= 13) {
        std::cerr << "[LOOKUP CARET] before=" << before.dump() << '\n';
        return fail("Initial click did not place caret inside contenteditable text");
    }
    const int expectedOffset = before.get("offset").asInt(-1);

    // Run Force Touch prepare (exact callback fired by NSImmediateActionGestureRecognizer on every trackpad click).
    bool prepDone = false;
    MacLookUpHit prepHit;
    app.prepareMacForceLookUpAtPointForTesting(winX, winY, [&](MacLookUpHit hit) {
        prepHit = std::move(hit);
        prepDone = true;
    });
    const auto prepDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (!prepDone && std::chrono::steady_clock::now() < prepDeadline) pump(10);
    // Allow any follow-up executeJavaScript queued by prepareMacForceLookUpAtPoint to run.
    pump(80);

    if (!prepDone || prepHit.term != "unforgettable") {
        std::cerr << "[LOOKUP CARET] prepDone=" << prepDone << " term=" << prepHit.term << '\n';
        return fail("prepareMacForceLookUpAtPoint did not measure the word under the pointer");
    }

    Json after = evalJson(
        "(() => { const s = window.getSelection(); const t = document.getElementById('t').firstChild;"
        " return { ranges: s ? s.rangeCount : -1, collapsed: s ? s.isCollapsed : false,"
        " sameNode: s && s.anchorNode === t, offset: s ? s.anchorOffset : -1 }; })()");
    if (after.get("ranges").asInt(0) != 1 || !after.get("collapsed").asBool(false) ||
        !after.get("sameNode").asBool(false) || after.get("offset").asInt(-1) != expectedOffset) {
        std::cerr << "[LOOKUP CARET] expectedOffset=" << expectedOffset << " after=" << after.dump() << '\n';
        return fail("prepareMacForceLookUpAtPoint cleared or moved the caret in contenteditable");
    }

    // Also verify a non-collapsed text selection is not wiped by Force Touch prepare.
    evalJson(
        "(() => { const t = document.getElementById('t').firstChild; const r = document.createRange();"
        " r.setStart(t, 2); r.setEnd(t, 8); const s = window.getSelection(); s.removeAllRanges(); s.addRange(r); return true; })()");
    prepDone = false;
    app.prepareMacForceLookUpAtPointForTesting(winX, winY, [&](MacLookUpHit) { prepDone = true; });
    const auto prep2Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (!prepDone && std::chrono::steady_clock::now() < prep2Deadline) pump(10);
    pump(80);
    Json afterRange = evalJson(
        "(() => { const s = window.getSelection(); return { ranges: s ? s.rangeCount : -1, text: s ? s.toString() : '' }; })()");
    if (afterRange.get("ranges").asInt(0) != 1 || afterRange.get("text").asString() != "forget") {
        std::cerr << "[LOOKUP CARET] afterRange=" << afterRange.dump() << '\n';
        return fail("prepareMacForceLookUpAtPoint cleared non-collapsed text selection");
    }

    // Verify light-on-dark pages report higher textLuma than bgLuma so Look Up highlights behind text.
    evalJson("(() => { document.body.style.background = '#181818'; document.getElementById('t').style.color = '#d8d8d8'; return true; })()");
    pump(60);
    prepDone = false;
    MacLookUpHit darkHit;
    app.prepareMacForceLookUpAtPointForTesting(winX, winY, [&](MacLookUpHit hit) {
        darkHit = std::move(hit);
        prepDone = true;
    });
    const auto prep3Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (!prepDone && std::chrono::steady_clock::now() < prep3Deadline) pump(10);
    if (!prepDone || darkHit.term != "unforgettable" || !(darkHit.textLuma > 0.7f && darkHit.bgLuma >= 0.f && darkHit.bgLuma < 0.2f)) {
        std::cerr << "[LOOKUP CARET] darkHit textLuma=" << darkHit.textLuma << " bgLuma=" << darkHit.bgLuma << '\n';
        return fail("prepareMacForceLookUpAtPoint did not measure dark-page text and background luminance");
    }

    // Verify gradient-clipped transparent text (background-clip:text; -webkit-text-fill-color:transparent)
    // and oklch backgrounds still report light-on-dark luminance instead of falling back to multiply.
    evalJson(
        "(() => { document.body.style.background = 'oklch(0.18 0 0)';"
        " const t = document.getElementById('t');"
        " t.style.backgroundImage = 'linear-gradient(90deg, #a3a3a3, #ffffff, #a3a3a3)';"
        " t.style.backgroundClip = 'text'; t.style.webkitBackgroundClip = 'text';"
        " t.style.color = 'transparent'; t.style.webkitTextFillColor = 'transparent'; return true; })()");
    pump(60);
    prepDone = false;
    MacLookUpHit gradHit;
    app.prepareMacForceLookUpAtPointForTesting(winX, winY, [&](MacLookUpHit hit) {
        gradHit = std::move(hit);
        prepDone = true;
    });
    const auto prep4Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (!prepDone && std::chrono::steady_clock::now() < prep4Deadline) pump(10);
    if (!prepDone || gradHit.term != "unforgettable" || !(gradHit.textLuma > 0.65f && gradHit.bgLuma >= 0.f && gradHit.bgLuma < 0.25f)) {
        std::cerr << "[LOOKUP CARET] gradHit textLuma=" << gradHit.textLuma << " bgLuma=" << gradHit.bgLuma << '\n';
        return fail("prepareMacForceLookUpAtPoint did not measure background-clip:text / oklch dark luminance");
    }

    // Measure the same word through different DOM boundaries using the live renderer.
    auto hitAt = [&](const Json& point) {
        auto result = std::make_shared<std::optional<MacLookUpHit>>();
        if (!point.isObject()) return MacLookUpHit{};
        app.prepareMacForceLookUpAtPointForTesting(
            web.x + float(point.get("x").asDouble()), web.y + float(point.get("y").asDouble()),
            [result](MacLookUpHit hit) { *result = std::move(hit); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (!*result && std::chrono::steady_clock::now() < deadline) pump(10);
        if (!*result) std::cerr << "[LOOKUP CARET] timed out waiting for hit\n";
        return result->value_or(MacLookUpHit{});
    };
    const auto points = evalJson(R"JS((() => {
        document.body.innerHTML = '<div id="outer"></div><input id="field"><textarea id="area"></textarea>' +
            '<input type="password" id="secret"><input id="masked" style="-webkit-text-security:disc">' +
            '<span id="word">wonderful</span> <a id="link" href="https://example.org/">wonderful</a>';
        const middle = el => {
            const b = el.getBoundingClientRect();
            return {x:b.left + b.width / 2, y:b.top + b.height / 2};
        };
        const outer = document.querySelector('#outer').attachShadow({mode:'open'});
        outer.innerHTML = '<div></div>';
        const inner = outer.firstChild.attachShadow({mode:'open'});
        inner.innerHTML = '<span>wonderful</span>';
        const points = {shadow:middle(inner.firstChild)};
        for (const el of document.querySelectorAll('input,textarea')) {
            el.style.cssText += ';display:block;font:16px/24px monospace;width:260px;padding:0;border:0';
            el.value = el.id === 'area' ? 'first line\nhello wonderful' : 'hello wonderful';
            const b = el.getBoundingClientRect();
            points[el.id] = {x:b.left + 100, y:b.top + (el.id === 'area' ? 36 : 12)};
        }
        points.word = middle(document.querySelector('#word'));
        points.link = middle(document.querySelector('#link'));
        const field = document.querySelector('#field');
        field.focus(); field.setSelectionRange(1,4);
        return points;
    })())JS");
    for (const char* key : {"shadow", "field", "area"}) {
        const auto& pt = points.get(key);
        const auto hit = hitAt(pt);
        const float x = web.x + float(pt.get("x").asDouble()), y = web.y + float(pt.get("y").asDouble());
        if (hit.term != "wonderful" || x < hit.rectX || x > hit.rectX + hit.rectW ||
            y < hit.rectY || y > hit.rectY + hit.rectH) {
            std::cerr << "[LOOKUP CARET] element=" << key << '\n';
            return fail("missing word or incorrect highlight bounds");
        }
    }
    if (!evalJson("document.activeElement.id === 'field' && document.activeElement.selectionStart === 1 && "
                  "document.activeElement.selectionEnd === 4").asBool(false))
        return fail("lookup changed the text field's selection or focus");
    for (const char* key : {"secret", "masked"}) {
        if (!hitAt(points.get(key)).term.empty()) return fail("lookup disclosed masked text");
    }
    evalJson("CanvasRenderingContext2D.prototype.getImageData = () => { throw Error('blocked'); }; true");
    const auto word = hitAt(points.get("word"));
    if (word.term != "wonderful" || word.textLuma != -1.f || word.bgLuma != -1.f)
        return fail("blocked canvas readback interrupted word lookup");
    if (hitAt(points.get("link")).linkUrl != "https://example.org/")
        return fail("blocked canvas readback interrupted link preview");
    return 0;
}
#endif

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--activation-peer") return runMacActivationPeer();
    safarium::configureUI();
    auto dir = fs::temp_directory_path() / ("SafariumLive-" + std::to_string(std::random_device{}()));
    if (!fs::create_directory(dir) || setenv("SAFARIUM_PROFILE_DIR", dir.c_str(), 1)) return 1;
    if (argc == 2 && std::string_view(argv[1]) == "--window-buttons") {
        int result;
        {
            SafariumApp app;
            result = exerciseMacWindowButtons(app);
        }
        fs::remove_all(dir);
        return result;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--verify-profiles") {
        const bool ok = exerciseProfileWindows();
        fs::remove_all(dir);
        return ok ? 0 : 1;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--verify-recent-details") {
        const int result = exerciseRecentDetails(dir);
        fs::remove_all(dir);
        return result;
    }
    if (argc >= 2 && std::string_view(argv[1]) == "--verify-notify-editor") {
        const int result = exerciseNotifyEditor(dir, argc >= 3 ? fs::path(argv[2]) : fs::path{});
        fs::remove_all(dir);
        return result;
    }
    if (argc >= 2 && std::string_view(argv[1]) == "--verify-menu-fade") {
        const int result = exerciseMenuDismissal(argc >= 3 ? fs::path(argv[2]) : fs::path{});
        fs::remove_all(dir);
        return result;
    }
    if (argc >= 2 && std::string_view(argv[1]) == "--verify-segment-lenses") {
        const int result = exerciseSegmentLenses(argc >= 3 ? fs::path(argv[2]) : dir / "shots");
        fs::remove_all(dir);
        return result;
    }
    if (argc >= 2 && std::string_view(argv[1]) == "--verify-settings-previews") {
        const int result = exerciseSettingsPreviews(dir, argc >= 3 ? fs::path(argv[2]) : fs::path{});
        fs::remove_all(dir);
        return result;
    }
    if (argc >= 2 && std::string_view(argv[1]) == "--verify-startpage-blur") {
        const int result = exerciseStartPageScrollBlur(argc >= 3 ? fs::path(argv[2]) : dir / "shots");
        fs::remove_all(dir);
        return result;
    }
    if (argc >= 2 && std::string_view(argv[1]) == "--verify-favorite-motion") {
        const int result = exerciseFavoriteMotion(argc >= 3 ? fs::path(argv[2]) : dir / "shots");
        fs::remove_all(dir);
        return result;
    }
    if (argc >= 2 && std::string_view(argv[1]) == "--verify-described-editor") {
        const fs::path shotDir = argc >= 3 ? fs::path(argv[2]) : (dir / "shots");
        const bool ok = exerciseDescribedEditorVisual(shotDir);
        fs::remove_all(dir);
        return ok ? 0 : 1;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--verify-window-handles") {
        const bool ok = exerciseWindowHandleIsolation();
        fs::remove_all(dir);
        return ok ? 0 : 1;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--toolbar-drags") {
        const bool ok = exerciseToolbarDrags(dir) && exerciseContentDrops(dir);
        fs::remove_all(dir);
        return ok ? 0 : 1;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--verify-followup") {
        const fs::path shotDir = fs::temp_directory_path() / "SafariumVerifyShots";
        const bool ok = exerciseFollowupVerification(shotDir, argc, argv);
        fs::remove_all(dir);
        return ok ? 0 : 1;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--verify-parity") {
        const bool ok = exerciseParityRegressions();
        fs::remove_all(dir);
        return ok ? 0 : 1;
    }
    if (argc >= 2 && std::string_view(argv[1]) == "--verify-five-fixes") {
        const bool ok = exerciseFiveFixesVerification(dir, argc, argv);
        fs::remove_all(dir);
        return ok ? 0 : 1;
    }
    const bool devToolsOnly = std::getenv("SAFARIUM_TEST_DEVTOOLS_ONLY") != nullptr;
    if (!devToolsOnly && (!exerciseBackgroundInsertion(false) || !exerciseBackgroundInsertion(true))) {
        std::cerr << "Background tab insertion failed\n";
        fs::remove_all(dir);
        return 1;
    }
    if (!devToolsOnly && !exerciseAddressBar()) {
        std::cerr << "Address bar dispatch failed\n";
        fs::remove_all(dir);
        return 1;
    }
    if (!devToolsOnly && !exerciseWindowHandleIsolation()) {
        std::cerr << "Window handle isolation failed\n";
        fs::remove_all(dir);
        return 1;
    }
    auto page = dir / "local.html";
    std::ofstream(page) << "<!doctype html><title>Loaded</title><h1>Local tab test</h1>";
    // Local-only URLs let the real renderer and CEF exercise overflow without network requests.
    Json favorites = Json::array();
    for (int i = 0; i < 20; ++i) {
        Json item = Json::object();
        item["title"] = Json("Local favorite " + std::to_string(i));
        item["url"] = Json("file://" + page.string() + "#" + std::to_string(i));
        favorites.push(std::move(item));
    }
    if (!Json::saveFile((dir / "bookmarks-cpp.json").string(), favorites, 0)) return 1;
    if (const auto* base = std::getenv("SAFARIUM_TEST_PROFILE_DATA")) {
        // Only the loopback fixture owns and removes the shared profile.
        const fs::path root(base);
        if (!root.filename().string().starts_with("SafariumNotify-") ||
            !fs::equivalent(root.parent_path(), dir.parent_path()) || fs::is_symlink(root) ||
            setenv("SAFARIUM_PROFILE_DIR", root.c_str(), 1)) return 1;
    }
    SafariumApp app;
    auto& engine = WebEngine::shared();
    int result = 1;
    if (engine.initialize(argc, argv, nullptr, &app.privacyEngine(), app.settingsStore().data().downloadsLocation)) {
        const bool activation = std::getenv("SAFARIUM_TEST_ACTIVATION_CLICK") != nullptr;
        if (std::getenv("SAFARIUM_TEST_SIDEBAR_SYNC")) {
            auto darkPage = dir / "dark-sidebar.html";
            std::ofstream(darkPage) <<
                "<!doctype html><html><head><title>DarkSidebarTest</title><style>"
                "html,body{margin:0;padding:0;background:#1e1e1f;min-height:2400px;}"
                ".rail{position:fixed;left:0;top:0;width:220px;height:100vh;background:#1b222c;}"
                ".card{margin:16px 16px 16px 240px;height:140px;background:#26282e;border-radius:10px;}"
                "</style></head><body><div class='rail'></div>"
                "<div class='card'></div><div class='card'></div><div class='card'></div>"
                "<div class='card'></div><div class='card'></div></body></html>";
            const char* dumpEnv = std::getenv("SAFARIUM_SIDEBAR_SYNC_DUMP_DIR");
            result = exerciseMacSidebarSync(app, "file://" + darkPage.string(), dumpEnv ? dumpEnv : "");
            engine.shutdown();
            fs::remove_all(dir);
            return result;
        }
        if (std::getenv("SAFARIUM_TEST_WINDOW_OPACITY")) {
            auto richPage = dir / "opacity-test.html";
            std::ofstream(richPage) <<
                "<!doctype html><html><head><title>OpacityTest</title><style>"
                "html,body{margin:0;padding:0;min-height:2000px;background:linear-gradient(135deg,#f0f9ff,#bae6fd 45%,#f472b6);font-family:system-ui;color:#0f172a;}"
                ".hero{padding:76px 32px 24px;}.card{margin:16px 32px;padding:24px;border-radius:16px;background:rgba(255,255,255,.72);}"
                "</style></head><body><div class='hero'><h1>Safarium Opacity Verification</h1></div>"
                "<div class='card'>Toolbar backdrop and native window opacity test content</div>"
                "<div class='card'>Second content card below fold</div></body></html>";
            auto darkPage = dir / "opacity-dark.html";
            std::ofstream(darkPage) <<
                "<!doctype html><html><head><title>OpacityDark</title><style>"
                "html,body{margin:0;padding:0;min-height:2000px;background:linear-gradient(135deg,#0f172a,#312e81 45%,#831843);font-family:system-ui;color:#f8fafc;}"
                ".hero{padding:76px 32px 24px;}.card{margin:16px 32px;padding:24px;border-radius:16px;background:rgba(255,255,255,.14);}"
                "</style></head><body><div class='hero'><h1>Safarium Dark Opacity Verification</h1></div>"
                "<div class='card'>Dark toolbar backdrop and glass crossfade test content</div>"
                "<div class='card'>Second dark content card below fold</div></body></html>";
            const char* dumpEnv = std::getenv("SAFARIUM_WINDOW_OPACITY_DUMP_DIR");
            result = exerciseMacWindowOpacity(app, "file://" + richPage.string(), "file://" + darkPage.string(), dumpEnv ? dumpEnv : "");
            engine.shutdown();
            fs::remove_all(dir);
            return result;
        }
        if (std::getenv("SAFARIUM_TEST_FULLSCREEN_INTERACTION")) {
            result = exerciseMacFullscreenInteraction(app);
            engine.shutdown();
            fs::remove_all(dir);
            return result;
        }
        if (activation || std::getenv("SAFARIUM_TEST_NATIVE_CONTEXT_MENU")) {
            const auto test = activation ? exerciseMacActivationClicks : exerciseMacContextMenu;
            result = test(app, "file://" + page.string());
            engine.shutdown();
            fs::remove_all(dir);
            return result;
        }
        const bool native = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES") != nullptr;
        auto runTests = [&](Renderer& renderer) {
            app.setReducedMotion(false);
            if (std::getenv("SAFARIUM_TEST_IMAGE_DRAG")) return exerciseImageDrag(dir);
            if (native) return exerciseNativeGestures(app, renderer, dir);
            if (std::getenv("SAFARIUM_TEST_TRANSITIONS")) return exercisePageTransitions(app, renderer, dir);
            if (devToolsOnly) return exerciseDevTools(app, page, renderer);
            if (const char* dragDir = std::getenv("SAFARIUM_TEST_DRAG_GLASS_DIR"))
                return exerciseDraggedTabGlass(app, renderer, dragDir);
            if (const char* glassDir = std::getenv("SAFARIUM_TEST_GLASS_REFLECTION_DIR"))
                return exerciseGlassReflection(app, page, renderer, glassDir);
            if (const char* zoomDir = std::getenv("SAFARIUM_TEST_ZOOM_SCROLL_DIR"))
                return exerciseZoomScrollFlicker(app, page, renderer, zoomDir);
            if (std::getenv("SAFARIUM_TEST_ZOOM_SCROLL"))
                return exerciseZoomScrollFlicker(app, page, renderer, dir / "zoom-scroll");
            if (std::getenv("SAFARIUM_TEST_PINCH_PERF"))
                return exercisePinchPerf(app, page, renderer);
            if (std::getenv("SAFARIUM_TEST_IDLE_ONLY")) return exerciseIdleFrames(app, page, renderer);
            if (std::getenv("SAFARIUM_TEST_PIP_ONLY")) return exercisePageTool(app, page, PageTool::PictureInPicture);
            if (std::getenv("SAFARIUM_TEST_TRANSLATE_ONLY")) return exercisePageTool(app, page, PageTool::Translate);
            if (std::getenv("SAFARIUM_TEST_PROGRESS_ONLY")) return exerciseProgressBarStability(app, renderer);
            if (std::getenv("SAFARIUM_TEST_NESTED_SCROLL_ONLY")) return exerciseNestedScrolling(app, page, renderer);
#ifdef __APPLE__
            if (std::getenv("SAFARIUM_TEST_LOOKUP_CARET")) return exerciseMacForceLookUpCaret(app, dir, renderer);
#endif
            if (const char* url = std::getenv("SAFARIUM_FIXTURE_URL")) {
                if (std::getenv("SAFARIUM_TEST_FAVICONS")) return exerciseFavicons(app, renderer, url);
                if (std::getenv("SAFARIUM_TEST_READER_ONLY")) return exerciseReader(app, renderer, url);
                if (std::getenv("SAFARIUM_TEST_APP_LINKS")) return exerciseAppLinks(app, renderer, url);
                if (std::getenv("SAFARIUM_TEST_PROFILE_DATA")) return exerciseProfileWebsiteData(app, renderer, url);
                if (std::getenv("SAFARIUM_TEST_DOWNLOADS_ONLY") || std::getenv("SAFARIUM_TEST_DOWNLOAD_SAVE_AS") ||
                    std::getenv("SAFARIUM_TEST_DOWNLOAD_WINDOWS"))
                    return exerciseDownloads(app, renderer, dir, url);
                return exerciseNotifyLive(app, renderer, url);
            }
            if (const char* probeDir = std::getenv("SAFARIUM_DROP_PROBE_DIR"))
                return exerciseDropProbe(app, renderer, probeDir);
            if (const char* uiDir = std::getenv("SAFARIUM_VERIFY_UI_FIXES_DIR"))
                return exerciseUiFixes(app, page, renderer, uiDir);
            if (std::getenv("SAFARIUM_TEST_EXTENSIONS_ONLY")) return exerciseExtensions(app, page, renderer);
            return exerciseTabs(app, page, renderer);
        };
        auto run = [&] {
            const auto* gestures = std::getenv("SAFARIUM_TEST_NATIVE_GESTURES");
            const bool portrait = gestures && std::string_view(gestures) == "refresh-fade";
            const bool inlineMenu = gestures && (std::string_view(gestures) == "inline" ||
                                                 std::string_view(gestures) == "passkeys");
            const auto window = native ? createMacOffscreenTestWindow(portrait ? refreshTestWidth : 1200,
                                                                      portrait ? refreshTestHeight : 800, inlineMenu) : 0;
            if (native && !window) return 1;
            if (window) app.setNativeWindowHandleForTesting(window);
            const int rc = runHeadlessSession(app, 2, runTests);
            app.closeWebTabs();
            if (window) {
                app.setNativeWindowHandleForTesting(0);
                destroyMacOffscreenTestWindow(window);
            }
            return rc;
        };
        result = native ? runMacWindowTest(run) : run();
        engine.shutdown();
    }
    fs::remove_all(dir);
    return result;
}
