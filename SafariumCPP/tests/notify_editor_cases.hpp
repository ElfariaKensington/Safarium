#pragma once

#include "safarium_app.hpp"
#include <filesystem>
#include <iostream>

// Use real sheet layout and button tracking with a manually completed analysis.
// Write competing edits through the same profile store as a second window.
inline int exerciseNotifyEditor(const std::filesystem::path& dir, const std::filesystem::path& shots) {
    using namespace lg;
    using namespace safarium;
    namespace fs = std::filesystem;
    SafariumApp app(false);
    return runHeadlessSession(app, 2, [&](Renderer& renderer) {
        auto fail = [](const char* message) { std::cerr << "Notify Me editor: " << message << '\n'; return 1; };
        NotifyMeStore store;
        NotifyMeTask draft;
        draft.url = "https://shop.example/item";
        draft.prompt = "Notify me when the price drops below 50";
        draft.summary = "Price below 50";
        draft.condition = NotifyCondition{NotifyOperation::below, {}, 50.};
        draft.target = NotifyTarget{"#cost", "div", "Price"};
        draft.schedule = {5, NotifyFrequency::minutes};
        double now = 1700000000;
        auto saved = store.saveTask(draft, now);
        if (!saved) return fail("Could not seed the isolated profile");

        NotifyPanel panel;
        ElementContext ctx{};
        ctx.vpW = 800;
        ctx.vpH = 650;
        ctx.windowActive = true;
        ctx.showButtonFocusRings = false;
        renderer.resize(1600, 1300, 2);
        DrawList frame;
        frame.backdrop.viewportW = ctx.vpW;
        frame.backdrop.viewportH = ctx.vpH;
        auto draw = [&](int frames = 1) {
            for (int i = 0; i < frames; ++i) {
                ctx.time += 1.f / 60;
                frame.clear();
                frame.backdrop.darkMode = ctx.darkMode;
                panel.draw(ctx, frame, renderer, makeThemeColors(ctx.darkMode));
            }
        };
        auto label = [&](std::string_view name) {
            for (const auto& t : frame.texts)
                if (t.text == name) return Vec2{t.x, t.y};
            return Vec2{-1, -1};
        };
        auto shows = [&](std::string_view text) {
            return std::any_of(frame.texts.begin(), frame.texts.end(), [&](const auto& t) {
                return t.color.w > .9f && t.text.find(text) != std::string::npos;
            });
        };
        auto capture = [&](const char* name) {
            if (shots.empty()) return true;
            fs::create_directories(shots);
            return renderer.captureNextFrameToPNG((shots / (std::string(name) + ".png")).string()) &&
                   renderer.renderImmediate(frame, true);
        };
        auto point = [&](InputEvent::Type type, Vec2 pos, bool control = false) {
            auto e = InputEvent::signal(type);
            e.x = pos.x; e.y = pos.y; e.ctrl = control;
            ctx.mouse = pos;
            panel.input(e, now);
        };
        auto click = [&](Vec2 pos) {
            point(InputEvent::MouseDown, pos);
            point(InputEvent::MouseUp, pos);
        };
        auto open = [&] {
            panel.openEditing(*saved, store, now);
            draw(35);
            return label("Delete");
        };
        int dismissals = 0, analyses = 0;
        NotifyBanner banner;
        GlassPress press;
        int edits = 0;
        banner.onEdit = [&] { ++edits; };
        for (bool dark : {false, true}) {
            ctx.darkMode = dark;
            frame.clear();
            banner.update(draft.url, store);
            banner.draw(ctx, frame, renderer, makeThemeColors(dark), {0, 52, ctx.vpW, 54}, press);
            const auto edit = label("Edit");
            if (edit.x < 0) return fail("Banner has no Edit button");
            auto event = [&](InputEvent::Type type, Vec2 at, bool control = false) {
                auto e = InputEvent::signal(type);
                e.x = at.x; e.y = at.y; e.ctrl = control;
                if (type == InputEvent::KeyDown) e.keyCode = KeyCode::Escape;
                press.input(e);
                return banner.input(e);
            };
            if (!event(InputEvent::ContextMenu, edit) || !event(InputEvent::ContextMenu, label("sf:bell")))
                return fail("Secondary click leaked through the banner");
            for (auto interrupt : {InputEvent::KeyDown, InputEvent::FocusLost, InputEvent::Cancel}) {
                event(InputEvent::MouseDown, edit);
                event(interrupt, edit);
                event(InputEvent::MouseUp, edit);
            }
            event(InputEvent::MouseDown, edit, true);
            event(InputEvent::MouseUp, edit, true);
            event(InputEvent::MouseDown, edit);
            event(InputEvent::MouseUp, {edit.x - 100, edit.y});
            if (edits) return fail("Cancelled banner press opened the editor");
            event(InputEvent::MouseDown, edit);
            event(InputEvent::MouseUp, edit);
            if (edits != 1) return fail("Edit did not activate exactly once");
            edits = 0;
        }
        ctx.darkMode = false;
        panel.onDismiss = [&] { ++dismissals; };
        panel.onAnalyze = [&](const std::string&) { ++analyses; };
        panel.open(draft.url + "?item=2", store, now);
        draw(35);
        if (label("Delete").x >= 0) return fail("Delete appeared in an unsaved draft");
        click(label("Edit"));
        draw(2);
        if (label("Edit").x >= 0 || !panel.isAnimating()) return fail("Schedule expansion did not start");
        panel.dismiss();
        draw(35);
        if (panel.isAnimating()) return fail("Interrupted schedule animation kept a dismissed editor awake");

        auto del = open();
        if (del.x < 0 || label("Cancel").x <= del.x || label("Done").x <= label("Cancel").x ||
            !capture("editor")) return fail("Missing or misplaced editor footer");
        point(InputEvent::MouseDown, del);
        draw(5);
        if (!capture("held")) return fail("Missing pressed frame");
        const Vec2 outside{del.x + 85, del.y};
        point(InputEvent::MouseMove, outside);
        draw(4);
        if (!capture("drag")) return fail("Missing drag frame");
        point(InputEvent::MouseUp, outside);
        draw(35);
        if (!capture("return")) return fail("Missing release frame");
        for (auto interruption : {InputEvent::FocusLost, InputEvent::Cancel, InputEvent::ContextMenu}) {
            point(InputEvent::MouseDown, del);
            point(interruption, del);
            point(InputEvent::MouseUp, del);
        }
        point(InputEvent::MouseDown, del, true);
        point(InputEvent::MouseUp, del, true);
        if (dismissals || !panel.isOpen() || !store.taskForURL(draft.url))
            return fail("Cancelled or secondary press deleted a reminder");

        // The edit ID stays constant even if another window changes its schedule.
        point(InputEvent::MouseDown, del);
        saved->schedule.interval = 10;
        saved = store.saveTask(*saved, now);
        if (!saved) return fail("Could not change the schedule in another window");
        point(InputEvent::MouseUp, del);
        draw(30);
        if (dismissals || !panel.isOpen() || !NotifyMeStore().taskForURL(draft.url))
            return fail("A stale Delete press removed another window's changes");
        if (!shows("alert has changed")) return fail("Stale edit did not explain how to recover");
        click(label("Done"));
        if (analyses) return fail("An outdated editor started analysis");
        panel.dismiss();
        draw(35);

        // The competing edit can also land after submission, before analysis resolves.
        ctx.darkMode = true;
        ctx.reducedMotion = true;
        del = open();
        click(label("Edit"));
        draw();
        const auto expanded = label("Delete");
        draw(35);
        if (expanded.y <= del.y || std::abs(label("Delete").y - expanded.y) > .5f)
            return fail("Reduced motion did not settle the schedule in one frame");
        del = expanded;
        click(label("Done"));
        if (analyses != 1) return fail("Done failed to start analysis");
        draw(15);
        click(del);
        if (dismissals || !store.taskForURL(draft.url)) return fail("Delete fired while analyzing");
        saved->prompt = "Notify when the price is below 40";
        saved->condition->number = 40.;
        saved = store.saveTask(*saved, now);
        if (!saved) return fail("Could not save the concurrent edit");
        panel.resolve({draft.summary, *draft.condition}, *draft.target, {"75", "en-US"});
        draw(35);
        if (!panel.isOpen() || store.tasks().front().prompt != saved->prompt || label("Delete").x < 0 ||
            !shows("alert has changed"))
            return fail("Analysis overwrote a newer edit");
        panel.dismiss();
        draw(35);

        // Routine checks advance the next check and digest without invalidating an edit.
        del = open();
        now = saved->nextCheck;
        auto run = store.beginDueCheck(now);
        if (!run || !store.finishCheck(*run, store.evaluate(*run, {"71", "en-US"}), true, now))
            return fail("Could not finish an ordinary check");
        const auto path = dir / "NotifyMe.json", backup = dir / "before-delete.json";
        fs::rename(path, backup);
        fs::create_directory(path);
        click(del);
        draw(30);
        if (!panel.isOpen() || dismissals || !store.taskForURL(draft.url) ||
            !shows("could not be deleted") || !capture("retry"))
            return fail("Failed delete lost the edit session");
        fs::remove(path);
        fs::rename(backup, path);
        click(label("Delete"));
        draw(35);
        if (panel.isOpen() || panel.isAnimating() || dismissals != 1 || store.taskForURL(draft.url) ||
            NotifyMeStore().taskForURL(draft.url) || label("Delete").x >= 0)
            return fail("Delete could not retry after storage recovered");

        // A daily schedule reveals two rows. Check the frames between the
        // collapsed and expanded layouts, including the compact header change.
        ctx.vpW = frame.backdrop.viewportW = Metrics::kWindowMinW;
        ctx.vpH = frame.backdrop.viewportH = Metrics::kWindowMinH;
        ctx.reducedMotion = false;
        renderer.resize(ctx.vpW * 2, ctx.vpH * 2, 2);
        draft.schedule = {1, NotifyFrequency::days, 14, 30};
        draft.prompt = "Notify me when the price of the tour including all transport and admission drops below 50.";
        saved = store.saveTask(draft, now);
        if (!saved || open().x < 0) return fail("Could not open a daily reminder in a short window");
        float lastTitle = label("Notify Me").y;
        bool stableHeader = true, separated = true, footerVisible = true;
        auto checkFrames = [&](const char* shot) {
            for (int i = 0; i < 35; ++i) {
                draw();
                const float title = label("Notify Me").y;
                if (title < 0 || std::abs(title - lastTitle) > 24) stableHeader = false;
                lastTitle = title;
                const auto frequency = label("Frequency").x >= 0 ? label("Frequency") : label("Date");
                const auto time = label("Time");
                if (time.x >= 0 && time.y - frequency.y < 26) separated = false;
                for (const auto& t : frame.texts) {
                    if (t.color.w < .01f) continue;
                    if (t.text.starts_with("Check ") && t.y - std::max(frequency.y, time.y) < 22) separated = false;
                    if (t.sizePt == 12 && t.color.x > t.color.y && frequency.y - t.y < 20) separated = false;
                }
                const float footer = label("Delete").y;
                if (footer <= 14 || footer + 14 > ctx.vpH - 8) footerVisible = false;
                if (i == 3 && !capture(shot)) return false;
            }
            return true;
        };
        click(label("Edit"));
        if (!checkFrames("expanding") || !shows("Time")) return fail("Missing expanded schedule");
        click(label("Done"));
        draw(20);
        panel.resolveError("Could not read that part of the page because the content has changed since this alert was created. Choose another part of the page and try again.");
        if (!checkFrames("error-enter") || !shows("Could not read")) return fail("Missing schedule error");
        click(label("At"));
        if (!checkFrames("error-exit") || !shows("Date") || shows("Could not read"))
            return fail("Changing the schedule left a stale error");
        if (!stableHeader) return fail("Compact header jumped during expansion");
        if (!separated) return fail("The schedule, error or summary overlapped");
        if (!footerVisible) return fail("Short window clipped the footer");
        return 0;
    });
}
