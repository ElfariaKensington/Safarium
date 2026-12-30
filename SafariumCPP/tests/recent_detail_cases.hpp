#pragma once

#include "safarium_app.hpp"
#include <cmath>
#include <ctime>
#include <filesystem>
#include <iostream>

// Run against an isolated profile before CEF starts. Use the rendered card
// positions so that layout, input routing and scroll restoration are exercised.
inline int exerciseRecentDetails(const std::filesystem::path& dir) {
    using namespace lg;
    using namespace safarium;
    auto profile = std::make_shared<BrowserProfile>();
    SafariumApp app(false, profile);
    return runHeadlessSession(app, 2, [&](Renderer& renderer) {
        auto& bar = app.toolbar();
        auto& history = app.historyStore();
        app.setViewport(900, 960);
        app.setSidebarOpen(false, true);
        app.onInput(InputEvent::signal(InputEvent::FocusGained));
        app.setReducedMotion(true);
        DrawList frame;
        auto settle = [&] {
            app.buildDrawList(frame, renderer);
            for (int i = 0; i < 36; ++i) app.tick(1.f / 60);
            app.buildDrawList(frame, renderer);
        };
        auto label = [&](std::string_view name, bool panel = false) {
            for (const auto& text : frame.texts) {
                if ((text.tier != 0) == panel && text.text == name)
                    return Vec2{text.x, text.y};
            }
            return Vec2{-1, -1};
        };
        auto point = [&](InputEvent::Type type, Vec2 pos) {
            auto event = InputEvent::signal(type);
            event.x = pos.x;
            event.y = pos.y;
            app.onInput(event);
        };
        auto click = [&](Vec2 pos) {
            point(InputEvent::MouseMove, pos);
            point(InputEvent::MouseDown, pos);
            point(InputEvent::MouseUp, pos);
            settle();
        };
        auto key = [&](uint32_t code) {
            auto event = InputEvent::signal(InputEvent::KeyDown);
            event.keyCode = code;
            app.onInput(event);
            settle();
        };
        auto scroll = [&](Vec2 pos, float dy) {
            for (auto phase : {ScrollPhase::Began, ScrollPhase::Ended}) {
                auto e = InputEvent::signal(InputEvent::Scroll);
                e.precise = true;
                e.phase = phase;
                e.x = pos.x;
                e.y = pos.y;
                e.dy = phase == ScrollPhase::Began ? dy : 0;
                app.onInput(e);
            }
            settle();
        };
        auto fail = [](const char* reason) { std::cerr << reason << '\n'; return 1; };
        {
            namespace fs = std::filesystem;
            const auto path = dir / "tab-groups-cpp.json", backup = dir / "groups-before-retry.json";
            if (!app.tabGroupStore().save()) return fail("Could not prepare tab groups");
            fs::rename(path, backup);
            fs::create_directory(path);
            if (app.createTabGroup("Books") >= 0) return fail("Created a group on a blocked path");
            settle();
            if (label("Couldn’t Save Tabs", true).x < 0) return fail("Missing tab group save error");
            fs::remove(path);
            fs::rename(backup, path);
            key(KeyCode::Return);
            if (label("Couldn’t Save Tabs", true).x >= 0 || app.createTabGroup("Books") != 1 ||
                !app.tabGroupStore().removeGroup(1)) return fail("Group save error did not allow a retry");
        }
        // A deep scroll should cost about as many draw commands as the first screen.
        {
            std::vector<HistoryEntry> pages;
            const double now = double(std::time(nullptr));
            for (int i = 0; i < 300; ++i) {
                const auto n = std::to_string(i);
                pages.push_back({"https://long.example/" + n, "Row " + n + " " + std::string(120, 'a'), 1, now - i});
            }
            if (!history.mergeImported(pages)) return fail("Could not seed a large topic");
            app.syncStoresToUi();
            settle();
            click(label("300 Pages"));
            auto checkRows = [&](bool top) {
                int count = 0;
                bool first = false;
                for (const auto& t : frame.texts) {
                    if (t.tier != 0 || !t.text.starts_with("Row ")) continue;
                    ++count;
                    first |= t.text.starts_with("Row 0 ");
                    if (!t.text.ends_with("…")) return false;
                }
                return count > 0 && count <= 18 && first == top;
            };
            if (!checkRows(true)) return fail("Large topic rendered offscreen rows at the top");
            scroll({450, 480}, -1800);
            if (!checkRows(false)) return fail("Deep scroll did not update the visible topic rows");
            key(KeyCode::Escape);
            if (history.clearSince(0) != 300) return fail("Could not clear the large topic");
            app.syncStoresToUi();
            settle();
        }
        auto seed = [&] {
            history.recordVisit("https://books.example/one", "First chapter");
            history.recordVisit("https://books.example/two", "Second chapter");
            app.syncStoresToUi();
            settle();
        };

        seed();
        click(label("2 Pages"));
        const auto pressed = label("Second chapter");
        if (pressed.x < 0) return fail("Could not open Recently Viewed history");
        point(InputEvent::MouseDown, pressed);
        history.recordVisit("https://books.example/one", "First chapter");
        app.syncStoresToUi();
        settle();
        if (std::abs(label("First chapter").x - pressed.x) > 1)
            return fail("History refresh did not reorder the fixture");
        point(InputEvent::MouseUp, pressed);
        settle();
        if (label("Open All").x < 0 || !bar.tabs[bar.selected].address.empty())
            return fail("Releasing on a replacement card opened the wrong page");

        // A failed write must leave the sheet, the clicked topic and its
        // visits intact until the user can retry the original operation.
        namespace fs = std::filesystem;
        const auto store = dir / "browsing-history.json";
        const auto backup = dir / "preserved.json";
        fs::rename(store, backup);
        fs::create_directory(store);
        app.setClearHistorySheetOpen(true);
        settle();
        key(KeyCode::Return);
        if (!app.isClearHistorySheetOpen() || history.entries().size() != 2)
            return fail("Clear History dismissed after a failed write");
        fs::remove(store);
        fs::rename(backup, store);
        key(KeyCode::Return);
        if (!app.isClearHistorySheetOpen() || history.entries().size() != 2)
            return fail("Dismissing the error retried Clear History without confirmation");
        const auto learned = dir / "suggestion-usage.json";
        profile->suggestionUsage.recordURLSelection("book", "https://books.example/one", "First chapter", false);
        fs::rename(learned, backup);
        fs::create_directory(learned);
        key(KeyCode::Return);
        if (!app.isClearHistorySheetOpen() || history.entries().size() != 2 ||
            HistoryStore().entries().size() != 2 || profile->suggestionUsage.learnedURLCandidates("book").empty())
            return fail("Clear History reported success while learned suggestions could not be removed");
        fs::remove(learned);
        fs::rename(backup, learned);
        key(KeyCode::Return);
        if (!app.isClearHistorySheetOpen() || SuggestionUsageStore().learnedURLCandidates("book").empty())
            return fail("Closing the suggestion error must leave the original selection available");
        key(KeyCode::Return);
        if (app.isClearHistorySheetOpen() || !history.entries().empty() ||
            !HistoryStore().entries().empty() || !SuggestionUsageStore().learnedURLCandidates("book").empty() ||
            label("Open All").x >= 0 || label("First chapter").x >= 0)
            return fail("Cleared visits remained open in the topic detail");

        seed();
        app.setViewport(900, 380);
        settle();
        scroll({450, 250}, 245 - label("2 Pages").y);
        const auto startPill = label("2 Pages");
        if (startPill.x < 0 || startPill.y > 380) return fail("Missing scrolled Start Page topic");
        click(startPill);
        if (label("Open All").x < 0) return fail("Scrolled Start Page topic did not open");
        key(KeyCode::Escape);
        if (std::abs(label("2 Pages").y - startPill.y) > 1)
            return fail("Returning from a short topic lost the Start Page scroll offset");

        bar.tabs[bar.selected].address = "https://other.example/";
        app.setReducedMotion(false);
        bar.focusAddress();
        settle();
        scroll(bar.addressPanel().center(), -120);
        const float before = bar.addressPanelScrollY();
        const auto panelPill = label("2 Pages", true);
        if (before < 10 || !bar.addressPanel().contains(panelPill))
            return fail("Missing scrolled address panel topic");
        click(panelPill);
        if (label("Open All", true).x < 0 || std::abs(bar.addressPanelScrollY()) > 1)
            return fail("Address detail did not open at the top");
        key(KeyCode::Escape);
        if (!bar.editing() || std::abs(bar.addressPanelScrollY() - before) > 1 ||
            std::abs(label("2 Pages", true).y - panelPill.y) > 1)
            return fail("Returning from a short topic lost the address panel scroll offset");
        click(label("2 Pages", true));
        auto query = InputEvent::signal(InputEvent::KeyDown);
        query.text = "unmatched search words";
        app.onInput(query);
        const auto searchHeight = bar.addressPanelHeight;
        settle();
        if (searchHeight <= 0 || bar.addressPanelHeight != searchHeight || label("Open All", true).x >= 0)
            return fail("Closing a topic overwrote the typed search panel");
        return 0;
    });
}
