#pragma once

#include "page_tool_cases.hpp"
#include "system_wheel.hpp"
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace safarium {

inline int exercisePageFeedback(SafariumApp& app, const std::filesystem::path& dir, auto draw) {
    using namespace lg;
    auto fail = [](const char* message) { std::cerr << "Page feedback: " << message << '\n'; return 1; };
    auto slot = [&]() -> const auto& { return app.activeWebSlotForTesting(); };
    auto wait = [&](auto predicate) {
        for (int i = 0; i < 280; ++i) if (predicate(draw())) return true;
        return false;
    };
    auto y = [](const DrawList& frame) {
        for (const auto& text : frame.texts)
            if (text.text.find("Can’t Open") != std::string::npos) return text.y;
        return -1.f;
    };
    auto spinner = [](const DrawList& frame) {
        for (const auto& image : frame.images)
            if (image.style.layer == ImageLayer::Backdrop && image.image.width() == 96 &&
                image.frame.w > 0 && image.frame.w < 40) return true;
        return false;
    };
    auto scroll = [&](ScrollPhase phase, float amount) {
        auto e = InputEvent::signal(InputEvent::Scroll);
        e.x = 420; e.y = 350; e.phase = phase; e.dy = amount; e.precise = phase != ScrollPhase::Unspecified;
        app.onInput(e);
    };
    auto move = [&](float x, float y) {
        auto e = InputEvent::signal(InputEvent::MouseMove);
        e.x = x; e.y = y;
        app.onInput(e);
    };
    app.onInput(InputEvent::signal(InputEvent::FocusGained));
#ifdef SAFARIUM_HEADLESS_TESTS
    app.setReducedMotion(false);
#endif
    const auto file = dir / "retry-after-failure.html";
    if (std::filesystem::exists(file)) return fail("Expected a missing test file");
    app.navigateActiveTab(testPageURL(file));
    if (!wait([&](const auto& frame) { return slot().failure.error() && y(frame) > 0; }))
        return fail("Missing document did not reach the browser error page");
    for (int i = 0; i < 20; ++i) draw();
    const float rest = y(draw());
    auto settled = [&](const auto& frame) {
        // A new contact before recoil finishes catches that same gesture.
        return std::abs(y(frame) - rest) < .01f && !spinner(frame) && !slot().failure.retrying();
    };
    scroll(ScrollPhase::Began, -80);
    if (y(draw()) > rest - 5) return fail("Bottom edge did not stretch");
    scroll(ScrollPhase::Ended, 0);
    if (!wait(settled)) return fail("Bottom edge did not settle");
    scroll(ScrollPhase::Began, 80);
    scroll(ScrollPhase::Changed, 56);
    const auto pulled = draw();
    if (y(pulled) <= rest + 20 || !spinner(pulled)) return fail("Pull did not move the error and show a spinner");
    scroll(ScrollPhase::Cancelled, 0);
    if (!wait(settled)) return fail("Cancelled error pull did not settle");
    for (int i = 0; i < 4; ++i) scroll(ScrollPhase::Unspecified, 1.f / wheelDetents(1.f));
    if (!wait([&](const auto& frame) { return spinner(frame) && y(frame) > rest + 10; }))
        return fail("Wheel pull did not advance");
    if (!wait([&](const auto&) { return slot().failure.retrying(); }))
        return fail("Wheel did not initiate a retry");
    if (!wait([&](const auto& frame) { return settled(frame) && slot().failure.error(); }))
        return fail("Repeated failure left the spinner active");
    app.toolbar().onAction(BrowserToolbar::Action::Reload, app.toolbar().selected);
    if (!slot().failure.retrying()) return fail("Toolbar retry did not start");
    app.toolbar().onAction(BrowserToolbar::Action::Stop, app.toolbar().selected);
    if (slot().failure.retrying() || !slot().failure.error())
        return fail("Stopped retry did not leave the failed page ready for a fresh pull");
    if (!wait([&](const auto& frame) { return settled(frame) && !slot().isLoading; }))
        return fail("Stopped retry did not settle");
    std::ofstream(file) << R"HTML(<!doctype html><title>Retry recovered</title>
        <a style="position:absolute;inset:40px auto auto 30px;width:320px;height:120px"
           href="https://example.com/settings">Open settings</a>
        <a style="position:absolute;inset:180px auto auto 30px;width:320px;height:120px"
           href="https://user@example.org/links">Other link</a>)HTML";
    scroll(ScrollPhase::Began, 75);
    scroll(ScrollPhase::Changed, 490);
    scroll(ScrollPhase::Ended, 0);
    if (!wait([&](const auto& frame) {
        return !slot().failure.error() && !slot().isLoading && !spinner(frame) &&
               app.toolbar().tabs.at(app.toolbar().selected).title == "Retry recovered";
    })) return fail("Pull did not retry the failed destination");
    const auto bounds = app.webBoundsForTesting();
    auto status = [&](const DrawList& frame) {
        std::string text;
        for (const auto& run : frame.texts)
            if (std::abs(run.y - (bounds.bottom() - 19.f)) < 2 && run.x >= bounds.x && run.x < bounds.x + 350)
                text += run.text;
        return text;
    };
    move(bounds.x + 110, bounds.y + 95);
    if (!wait([&](const auto& frame) { return status(frame) == "https://example.com/settings"; }))
        return fail("Lower-left link destination was missing");
    move(bounds.x + 110, bounds.y + 215);
    if (!wait([&](const auto& frame) { return status(frame) == "https://example.org/links"; }))
        return fail("Link switch leaked user information or showed the old URL");
    move(bounds.x + 390, bounds.y + 360);
    if (!wait([&](const auto& frame) { return status(frame).empty(); }))
        return fail("Stale destination remained over the page");
#ifdef SAFARIUM_HEADLESS_TESTS
    app.setReducedMotion(true);
#endif
    move(bounds.x + 120, bounds.y + 90);
    if (!wait([&](const auto& frame) { return status(frame) == "https://example.com/settings"; }))
        return fail("Link status did not return on re-entry");
    app.onInput(InputEvent::signal(InputEvent::PointerLeave));
    if (!status(draw()).empty()) return fail("Link status survived pointer exit");
    std::cout << "Error page stretch, cancelled pull, repeated failure, recovery and link status passed\n";
    return 0;
}

} // namespace safarium
