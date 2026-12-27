#pragma once

#include "page_tool_cases.hpp"

namespace safarium {

inline int exerciseFavicons(SafariumApp& app, lg::Renderer& renderer, const std::string& fixture) {
    auto fail = [](const char* message) { std::cerr << "Favicon: " << message << '\n'; return 1; };
    const auto root = fixture.substr(0, fixture.rfind('/'));
    auto& bar = app.toolbar();
    app.setViewport(1200, 800);
    renderer.resize(2400, 1600, 2);
    app.setSidebarOpen(true, true);
    auto draw = [&] {
        pumpTestPage();
        app.tick(.016f);
        lg::DrawList frame;
        app.buildDrawList(frame, renderer);
        return frame;
    };
    // Chromium can reannounce the same PNG after a color scheme change.
    auto sameMark = [](const lg::Image& a, const lg::Image& b) {
        return a && b && a.width() == b.width() && a.height() == b.height() &&
               std::ranges::equal(a.pixels(), b.pixels());
    };
    auto load = [&](const char* path) {
        app.navigateActiveTab(root + path);
        for (int i = 0; i < 400; ++i) {
            draw();
            if (!app.isActiveWebLoading() && app.activeWebSlotForTesting().pageIcon) return true;
        }
        return false;
    };
    if (!load("/icon-red")) return fail("First page did not supply a mark");
    const int first = bar.selected;
    const auto red = app.activeWebSlotForTesting().pageIcon;
    bar.newTab();
    if (!load("/icon-blue")) return fail("Second page did not supply a mark");
    const int second = bar.selected;
    const auto blue = app.activeWebSlotForTesting().pageIcon;
    if (first == second || red.onDark || blue.onDark || red.original.pixels()[3] || blue.original.pixels()[3] ||
        std::ranges::equal(red.original.pixels(), blue.original.pixels()))
        return fail("Two pages on one host must have distinct transparent color icons");
    bar.newTab();
    if (!load("/icon-ink")) return fail("Missing monochrome mark");
    const auto mono = app.activeWebSlotForTesting().pageIcon;
    if (!mono.onDark) return fail("Missing dark variant");
    const auto light = mono.onDark.pixels(), original = mono.original.pixels();
    bool contrast = false;
    for (size_t k = 3; k < light.size(); k += 4) {
        if (light[k] != original[k]) return fail("Dark variant changed the alpha mask");
        contrast |= light[k] == 255 && original[k-1] < 50 && light[k-1] > 205;
    }
    if (!contrast) return fail("Dark mark had no light equivalent");
    const int third = bar.selected;
    for (bool dark : {false, true}) {
        app.setDarkMode(dark, true);
        app.executeActiveTabJs(dark ? "document.documentElement.style.background='#151515'" :
                                      "document.documentElement.style.background='white'");
        for (int i = 0; i < 120 && app.activeWebSlotForTesting().darkPage != dark; ++i) draw();
        for (int i = 0; i < 30; ++i) draw();
        const auto frame = draw();
        if (app.activeWebSlotForTesting().darkPage != dark) return fail("Page appearance did not change");
        for (int index : {first, second, third}) {
            const auto& expected = index == first ? red.original : index == second ? blue.original :
                                   dark ? mono.onDark : mono.original;
            lg::DrawList ink;
            lg::ElementContext ctx{};
            ctx.darkMode = dark;
            ctx.windowActive = true;
            if (!bar.tabs[index].favicon) return fail("Missing toolbar artwork");
            bar.tabs[index].favicon(ctx, ink, {0,0,16,16}, .75f);
            if (ink.images.size() != 1 || !ink.uiMainRects.empty() ||
                !sameMark(ink.images.front().image, expected) || ink.images.front().style.opacity != .75f)
            {
                std::cerr << "Index " << index << " dark " << dark << " toolbar images " << ink.images.size()
                          << " rectangles " << ink.uiMainRects.size() << '\n';
                return fail("Wrong toolbar artwork or opacity");
            }
            bool found = false;
            for (const auto& call : frame.images) {
                const auto r = call.frame;
                if (r.x > 230 || r.y < 50 || r.w != 18 || !sameMark(call.image, expected)) continue;
                if (call.style.scale != lg::ImageScale::Fit || call.style.radius || call.style.clipRect.w <= 0)
                    return fail("Sidebar stretched or cropped a mark");
                auto plate = [&](const auto& rects) {
                    return std::any_of(rects.begin(), rects.end(), [&](const auto& rect) {
                        return rect.x == r.x && rect.y == r.y && rect.w == r.w && rect.h == r.h && rect.fillColor.w > 0;
                    });
                };
                if (plate(frame.uiMainRects) || plate(frame.uiOverlayRects) || plate(frame.backdropRects))
                    return fail("Sidebar added a solid plate behind a transparent icon");
                found = true;
            }
            if (!found) return fail("Sidebar lost a page-specific mark");
        }
        if (auto dir = std::getenv("SAFARIUM_FAVICON_SHOTS")) {
            auto path = std::filesystem::path(dir) / (dark ? "dark.png" : "light.png");
            if (!renderer.captureNextFrameToPNG(path.string()) || !renderer.renderImmediate(frame, true))
                return fail("Could not capture sidebar");
        }
    }
    app.selectTab(first);
    for (int i = 0; i < 20; ++i) draw();
    if (!sameMark(app.activeWebSlotForTesting().pageIcon.original, red.original))
        return fail("Tab switch lost its mark");
    return 0;
}

} // namespace safarium
