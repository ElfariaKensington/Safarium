#pragma once

#include "safarium_app.hpp"
#include "notify_page.hpp"
#include "cli_provider.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>

// Run inside the existing headless renderer session and its isolated profile.
// HTTP is limited to a loopback fixture provided by notify_loopback.py.
inline int exerciseNotifyLive(safarium::SafariumApp& app, lg::Renderer& renderer, const std::string& url) {
    using namespace safarium;
    using namespace lg;
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    auto fail = [](const char* reason) { std::cerr << "Notify Me live: " << reason << '\n'; return 1; };
    if (!std::getenv("SAFARIUM_PROFILE_DIR") || !url.starts_with("http://127.0.0.1:") ||
        !url.ends_with("/index.html") || !isNotifyPageURL(url)) return fail("An isolated loopback fixture is required");
    if (NotifyMeStore().taskForURL(url)) return fail("Fixture profile already contains alerts");
    auto& bar = app.toolbar();
    auto until = [&](auto ready, std::chrono::milliseconds timeout = 8000ms) {
        const auto deadline = Clock::now() + timeout;
        while (Clock::now() < deadline) {
            app.tick(.01f);
            if (ready()) return true;
            std::this_thread::sleep_for(10ms);
        }
        return false;
    };
    auto pumpFor = [&](std::chrono::milliseconds duration) {
        const auto deadline = Clock::now() + duration;
        while (Clock::now() < deadline) {
            app.tick(.01f);
            std::this_thread::sleep_for(10ms);
        }
    };
    auto draw = [&] { DrawList dl; app.buildDrawList(dl, renderer); return dl; };
    auto visible = [&](const std::string& label) {
        const auto dl = draw();
        return std::any_of(dl.texts.begin(), dl.texts.end(), [&](const auto& t) { return t.text == label; });
    };
    auto hit = [&](const std::string& label) {
        const auto dl = draw();
        for (const auto& t : dl.texts) {
            if (t.text != label) continue;
            auto event = InputEvent::signal(InputEvent::MouseDown);
            event.x = t.x;
            event.y = t.y;
            app.onInput(event);
            event.type = InputEvent::MouseUp;
            app.onInput(event);
            return true;
        }
        return false;
    };
    auto key = [&](uint32_t code) {
        auto event = InputEvent::signal(InputEvent::KeyDown);
        event.keyCode = code;
        app.onInput(event);
    };
    auto enterPrompt = [&](const std::string& prompt, bool replace = false) {
        if (replace) {
            auto event = InputEvent::signal(InputEvent::KeyDown);
            event.cmd = true; // Accepted by TextEditState on both supported hosts.
            event.ch = 'a';
            app.onInput(event);
        }
        auto event = InputEvent::signal(InputEvent::KeyDown);
        event.text = prompt;
        app.onInput(event);
    };
    auto persisted = [&] {
        NotifyMeStore store;
        std::vector<NotifyMeTask> out;
        if (const auto* task = store.taskForURL(url)) out.push_back(*task);
        return out;
    };
    auto choicesVisible = [&] {
        return visible("Set Up Alert") && visible("AI") && visible("Local Parser") && visible("?");
    };
    auto chooseLocal = [&] { return until(choicesVisible) && hit("Local Parser"); };
    auto captureChoice = [&](const char* name) {
        const char* path = std::getenv(name);
        if (!path) return true;
        pumpFor(300ms);
        auto frame = draw();
        return renderer.captureNextFrameToPNG(path) && renderer.renderImmediate(frame, true);
    };
    auto waitForPanelClose = [&] { return until([&] { return !visible("Notify Me"); }); };

    app.navigateActiveTab(url);
    if (!until([&] { return !app.isActiveWebLoading() && bar.tabs[bar.selected].title == "Local test"; }))
        return fail("Loopback document did not finish loading");
    pumpFor(400ms);
    if (!bar.onPageItem) return fail("Page menu dispatch is unavailable");

    auto pointer = [&](auto type, float x, float y) {
        auto ev = InputEvent::signal(type);
        ev.x = x;
        ev.y = y;
        app.onInput(ev);
    };
    auto openMenu = [&] {
        // Closing a neighboring tab can leave the field in motion. Hit
        // the displayed page button, as BrowserToolbar::hit does.
        const auto tabs = bar.captureVisualTabRects();
        if (bar.selected < 0 || bar.selected >= int(tabs.size())) return false;
        const auto& tab = tabs[bar.selected];
        const float x = bar.tabLayout == "compact" ? tabControls(tab).page : tab.x + 20.f;
        for (auto type : {InputEvent::MouseMove, InputEvent::MouseDown, InputEvent::MouseUp})
            pointer(type, x, tab.center().y);
        for (int i = 0; i < 90; ++i) app.tick(1.f / 60);
        return bar.menuOpen();
    };

    if (std::getenv("SAFARIUM_TEST_PAGE_WORKFLOWS")) {
        auto multiline = [&](const char* name) {
            auto rows = [&](const std::string& label) {
                const auto frame = draw();
                for (const auto& t : frame.texts)
                    if (t.text == label) return int(std::round(t.clipRect.w / 16.f));
                return 0;
            };
            auto checkFocus = [&](const DrawList& frame, const std::string& lastLine) {
                int rings = 0;
                Rect ring{};
                for (const auto& r : frame.uiOverlayRects) {
                    if (r.radius != 20.f || r.w < 280 || r.borderColor.w < .25f || r.borderColor.z - r.borderColor.x < .35f) continue;
                    ring = {r.x, r.y, r.w, r.h};
                    ++rings;
                }
                if (rings != 1) return false;
                for (const auto& t : frame.texts)
                    if (t.text.ends_with(lastLine) && ring.contains({t.x, t.y}))
                        return std::abs(ring.h - t.clipRect.w - (t.clipRect.w > 16.f ? 21.f : 25.f)) < 1.f;
                return false;
            };
            enterPrompt("First line", true);
            if (!checkFocus(draw(), "First line")) return fail("Expected a single focus ring immediately on focus");
            if (rows("First line") != 1) return fail("Prompt did not start with one row");
            auto newline = InputEvent::signal(InputEvent::KeyDown);
            newline.keyCode = KeyCode::Return;
            newline.shift = true;
            app.onInput(newline);
            enterPrompt("Second line");
            if (rows("Second line") != 2) return fail("Shift+Return did not grow the prompt");
            enterPrompt("\nThird line\nFourth line");
            if (rows("Fourth line") != 3 || visible("First line") || !visible("Second line"))
                return fail("Prompt did not scroll to its final three rows");
            auto wheel = InputEvent::signal(InputEvent::Scroll);
            const auto frame = draw();
            for (const auto& t : frame.texts)
                if (t.text == "Third line") { wheel.x = t.x + 8; wheel.y = t.y; }
            wheel.dy = 32;
            app.onInput(wheel);
            if (!visible("First line") || visible("Fourth line")) return fail("Prompt did not scroll up");
            enterPrompt("!");
            if (rows("Fourth line!") != 3) return fail("Typing did not reveal the caret after scrolling");
            for (int i = 0; i < 40; ++i) { app.tick(1.f / 60); draw(); }
            enterPrompt("Highlight new posts from the people I follow and show a small blue marker next to each title until I have read the article", true);
            const auto wrapped = draw();
            if (!checkFocus(wrapped, "article")) return fail("Focus ring did not follow the multiline field");
            int count = 0;
            for (const auto& t : wrapped.texts)
                if (std::abs(t.clipRect.w - 48.f) < .1f && t.x > 0 && t.sizePt == 13.5f) ++count;
            if (count != 3) return fail("Soft wraps did not fit three rows");
            auto capture = [&](const DrawList& frame, const char* suffix) {
                const auto* shots = std::getenv("SAFARIUM_PROMPT_SHOTS");
                if (!shots) return true;
                renderer.resize(int(frame.backdrop.viewportW * 2), int(frame.backdrop.viewportH * 2), 2);
                return renderer.captureNextFrameToPNG(std::string(shots) + "/" + name + suffix + ".png") &&
                       renderer.renderImmediate(frame, true);
            };
            if (!capture(wrapped, "")) return fail("Prompt capture failed");
            app.setViewport(834, 460);
            enterPrompt("!");
            const auto compact = draw();
            float lastLine = 0, footer = 0;
            for (const auto& t : compact.texts) {
                if (t.text.ends_with("article!")) lastLine = t.y;
                if (t.text == "Cancel") footer = t.y;
            }
            if (!lastLine || lastLine + 24 > footer || footer + 14 > 460)
                return fail("Compact prompt or footer clipped");
            if (!capture(compact, "-compact")) return fail("Compact prompt capture failed");
            app.setViewport(wrapped.backdrop.viewportW, wrapped.backdrop.viewportH);
            draw();
            enterPrompt("Short", true);
            return rows("Short") == 1 ? 0 : fail("Prompt did not shrink after replacement");
        };
        // Exercise the actual anchored popup, including the hit targets and the rendered padding.
        if (!openMenu()) return fail("Page menu button did not open");
        const auto menu = draw();
        const auto surface = std::find_if(menu.glassOverlay.begin(), menu.glassOverlay.end(),
            [](const auto& g) { return g.menuSurface && g.shapeCount == 2; });
        if (surface == menu.glassOverlay.end()) return fail("Missing page menu surface");
        const auto& body = surface->shapes[0];
        const float left = body.cx - body.hx, top = body.cy - body.hy;
        pointer(InputEvent::MouseMove, left + 50, top + 30);
        pumpFor(250ms);
        auto hover = draw();
        if (const char* path = std::getenv("SAFARIUM_PAGE_MENU_CAPTURE"))
            if (!renderer.captureNextFrameToPNG(path) || !renderer.renderImmediate(hover, true))
                return fail("Menu capture failed");
        if (body.hx != 132 || body.hy != 123) return fail("Expected 264 by 246 point popup");
        struct Row { const char* label; const char* icon; float size, center; };
        const Row rows[] = {
            {"Hide Distracting Items…", "sf:eye.slash", 10, 30},
            {"Describe Extension…", "sf:plus.square", 12, 58},
            {"Notify Me…", "sf:bell", 13, 86},
            {"Zoom", "sf:plus.magnifyingglass", 12, 132},
            {"Find on Page…", "sf:doc.text.magnifyingglass", 13, 160},
            {"Reload Page", "sf:arrow.clockwise", 12, 188},
            {"Website Settings…", "sf:gear", 12, 216}
        };
        for (const auto& row : rows) {
            auto hasText = [&](const char* value, float x, float size) {
                return std::any_of(hover.texts.begin(), hover.texts.end(), [&](const auto& t) {
                    return t.text == value && std::abs(t.x - left - x) < 1 &&
                           std::abs(t.y - top - row.center) < 1 && t.sizePt == size;
                });
            };
            if (!hasText(row.label, 44, 13) || !hasText(row.icon, 28.5f, row.size)) return fail(row.label);
        }
        if (std::none_of(hover.uiOverlayRects.begin(), hover.uiOverlayRects.end(), [&](const auto& r) {
                return std::abs(r.x - left - 16) < 1 && std::abs(r.y - top - 16) < 1 &&
                       r.w == 232 && r.h == 28 && r.radius == 6 && r.fillColor.z > .8f;
            })) return fail("Missing inset page menu highlight");

        if (!hit("Notify Me…") || !until([&] { return visible("Notify Me") && !bar.menuOpen(); }))
            return fail("Notify Me row did not open its panel");
        key(KeyCode::Return);
        if (!visible("Notify Me") || !persisted().empty() || !hit("Edit"))
            return fail("Empty prompt unexpectedly submitted");
        pumpFor(400ms);
        if (!visible("Frequency") || !hit("At") || !visible("Date") || !hit("Every") || !visible("Frequency"))
            return fail("Switching between one-time and recurring schedules failed");
        if (!hit("Describe a change…") || multiline("notify")) return fail("Notify Me multiline input failed");
        if (!hit("Cancel") || !waitForPanelClose() || !persisted().empty())
            return fail("Cancel persisted a schedule");

        std::string error;
        auto& providers = app.aiProviderStore();
        const auto endpoint = url.substr(0, url.rfind('/')) + "/v1/chat/completions";
        if (!providers.save(AIFeature::DescribedExtension, {AIProvider::Local,"fixture",endpoint}, "", error))
            return fail(error.c_str());
        if (!openMenu() || !hit("Notify Me…") || !until([&] { return visible("Notify Me"); }))
            return fail("Reopening Notify Me failed");
        enterPrompt("Notify me when the listing looks appealing");
        draw();
        key(KeyCode::Return);
        if (!until(choicesVisible) || !hit("Local Parser") || !choicesVisible() || !persisted().empty())
            return fail("An unsupported request enabled the local parser");
        if (!captureChoice("SAFARIUM_NOTIFY_DISABLED_CAPTURE") || !hit("?") || !visible("How it works") ||
            !captureChoice("SAFARIUM_NOTIFY_HELP_CAPTURE") || !hit("?") || !choicesVisible())
            return fail("Help did not return to the alert");
        key(KeyCode::Escape);
        if (!visible("Notify Me") || !persisted().empty())
            return fail("Method help or Back lost the unsaved prompt");
        enterPrompt("when the price drops", true);
        draw(); key(KeyCode::Return);
        if (!until(choicesVisible) || !hit("Local Parser") || !choicesVisible() || !persisted().empty())
            return fail("A loose price-change guess enabled the local parser");
        key(KeyCode::Escape);
        if (!visible("Notify Me")) return fail("Escape did not return to editing");
        app.navigateActiveTab(url + "?other=1");
        if (!until([&] { return !app.isActiveWebLoading() && bar.tabs[bar.selected].address == url + "?other=1" &&
                                !visible("Notify Me"); })) return fail("Navigation left the old setup open");
        app.executeActiveTabJs("history.back()");
        if (!until([&] { return !app.isActiveWebLoading() && bar.tabs[bar.selected].address == url; }) ||
            visible("Notify Me") || !persisted().empty()) return fail("Back restored a cancelled alert");

        auto describe = [&] {
            return openMenu() && hit("Describe Extension…") && until([&] { return visible("Describe an Extension"); });
        };
        if (!describe() || !hit("Improve Focus") || !until([&] { return visible("Make the web page grayscale"); }))
            return fail("Describe Extension category did not expose its suggestions");
        pumpFor(350ms);
        if (!hit("Make the web page grayscale") || multiline("example"))
            return fail("Suggestion multiline input failed");
        if (!hit("Describe something else…") || multiline("custom"))
            return fail("Custom multiline input failed");
        key(KeyCode::Escape);
        if (!until([&] { return !visible("Describe an Extension"); })) return fail("Escape did not dismiss Describe");
        const auto installed = app.extensionStore().extensions().size();
        if (!describe() || !hit("Describe something else…")) return fail("Could not open custom description");
        pumpFor(350ms);
        if (multiline("describe")) return fail("Describe multiline input failed");
        enterPrompt("Malformed fixture", true);
        if (!hit("Next") || !hit("Create") || !until([&] { return visible("AI Settings…"); }) ||
            visible("Reviewed fixture") || app.extensionStore().extensions().size() != installed)
            return fail("Invalid provider output was not rejected before review");
        key(KeyCode::Escape);
        if (!until([&] { return !visible("Describe an Extension"); }) ||
            !describe() || !hit("Describe something else…")) return fail("Could not retry a failed description");
        enterPrompt("Show a local stylesheet");
        if (!hit("Next") || !hit("Create") || !until([&] { return visible("Reviewed fixture") && !visible("Cancel"); }))
            return fail("Custom description did not reach review");
        if (app.extensionStore().extensions().size() != installed ||
            !openMenu() || !hit("Describe Extension…") || !visible("Website Access"))
            return fail("Describe Extension did not reopen the pending review");
        if (!hit("Delete") ||
            !until([&] { return visible("Delete Extension"); }) || !hit("Delete Extension") ||
            !until([&] { return !visible("Reviewed fixture") && !visible("Website Access"); }) ||
            app.extensionStore().extensions().size() != installed)
            return fail("Discarding an unsaved draft left a preview or registered an extension");
        if (!describe() || !visible("Improve Focus")) return fail("Discarded draft blocked a new description");
        key(KeyCode::Escape);
        if (!until([&] { return !visible("Describe an Extension"); })) return fail("Describe stayed open");

        // Check the provider response against the real DOM in the isolated world.
        for (const std::string prompt : {"Automatic fixture", "Missing fixture", "Unknown element fixture"}) {
            auto request = std::make_shared<NotifyAIRequest>();
            bool done = false;
            std::optional<NotifyAnalysis> analysis;
            error.clear();
            analyzeNotificationAI(*app.activeWebSlotForTesting().tab, url, prompt, providers, request,
                [&](std::optional<NotifyAnalysis> result, std::string reason) {
                    analysis = std::move(result);
                    error = std::move(reason);
                    done = true;
                });
            if (!until([&] { return done; })) return fail("AI analysis timed out");
            if (prompt == "Automatic fixture") {
                if (!analysis || !error.empty() || analysis->destination ||
                    analysis->plan.condition.operation != NotifyOperation::below ||
                    analysis->plan.condition.number != 50 ||
                    analysis->plan.condition.matches(analysis->sample, "") != false)
                    return fail("Automatic AI rule did not become an independent local check");
            } else if (analysis || error.empty()) return fail("Accepted missing or invented evidence");
        }
        // Use a separate scheduler, with real background tabs and a local provider.
        // Inject delivery so this test cannot create a system notification.
        NotifyService service;
        struct Stop { NotifyService& service; ~Stop() { service.stop(); } } stop{service};
        int sent = 0;
        service.deliver = [&](const NotifyMeTask&, const std::string&) { ++sent; return true; };
        for (const std::string prompt : {"Bad quote fixture", "Unmet fixture", "Met fixture"}) {
            NotifyMeTask task;
            task.url = url;
            task.prompt = prompt;
            task.summary = "Review the listing";
            task.aiDestination = configuredNotifyAI(providers);
            task.priorEvidence = std::vector<std::string>{"previous"};
            task.schedule = {1, NotifyFrequency::minutes};
            const double start = notificationTime();
            auto saved = service.store.saveTask(task, start);
            if (!saved) return fail("Reviewed alert could not be scheduled");
            const auto began = Clock::now();
            service.tick(start + 61);
            if (!service.isBusy() || !until([&] {
                    service.tick(start + 61 + std::chrono::duration<double>(Clock::now() - began).count());
                    return !service.isBusy();
                })) return fail("Scheduled AI review did not finish");
            const bool met = prompt == "Met fixture";
            const auto stored = persisted();
            if (stored.size() != 1 || stored[0].wasMatching != met || sent != int(met) ||
                (stored[0].priorEvidence == task.priorEvidence) != (prompt == "Bad quote fixture") ||
                !service.store.removeTask(saved->id)) return fail(prompt.c_str());
        }
        // Regression: a clock element without prompt keywords must not be evicted by 95 keyword-heavy results.
        {
            NotifyMeTask task;
            task.url = url.substr(0, url.find('/', 7)) + "/crowded-clock";
            task.prompt = "time showing 16:06 or above";
            task.summary = "Notify when time reaches 16:06.";
            task.aiDestination = configuredNotifyAI(providers);
            task.priorEvidence = std::vector<std::string>{"previous"};
            task.schedule = {1, NotifyFrequency::minutes};
            const double start = notificationTime();
            auto saved = service.store.saveTask(task, start);
            if (!saved) return fail("Crowded clock alert could not be scheduled");
            const auto began = Clock::now();
            service.tick(start + 61);
            if (!service.isBusy() || !until([&] {
                    service.tick(start + 61 + std::chrono::duration<double>(Clock::now() - began).count());
                    return !service.isBusy();
                })) return fail("Crowded clock AI review did not finish");
            const auto stored = persisted();
            if (stored.size() != 1 || !stored[0].wasMatching || sent != 2 ||
                !service.store.removeTask(saved->id)) return fail("Crowded clock element was dropped before AI verification");
        }
        return 0;
    }

    // Exercise the source picker on a disposable element of the live page.
    app.executeActiveTabJs("window.distractionFixture=document.createElement('aside');"
                           "distractionFixture.id='distraction-fixture';distractionFixture.textContent='Temporary fixture';"
                           "distractionFixture.style='position:fixed;left:240px;top:140px;width:180px;height:60px;background:#ddd';"
                           "document.body.append(distractionFixture);document.title='Distraction fixture ready';");
    if (!until([&] { return bar.tabs[bar.selected].title == "Distraction fixture ready"; }))
        return fail("Distraction fixture did not load");
    auto tabSymbol = [&](const char* symbol, bool click) {
        const auto frame = draw();
        const auto tab = bar.tabRect(bar.selected);
        for (const auto& text : frame.texts) {
            if (text.text != symbol || !tab.contains({text.x,text.y})) continue;
            if (click) {
                auto event = InputEvent::signal(InputEvent::MouseDown);
                event.x = text.x; event.y = text.y; app.onInput(event);
                event.type = InputEvent::MouseUp; app.onInput(event);
            }
            return true;
        }
        return false;
    };
    auto selectDistraction = [&] {
        const auto frame = draw();
        for (const auto& image : frame.images) {
            if (image.image.width() != app.activeWebFrameWidth() || image.image.height() != app.activeWebFrameHeight()) continue;
            auto event = InputEvent::signal(InputEvent::MouseMove);
            event.x = image.frame.x + 280; event.y = image.frame.y + 160; app.onInput(event);
            event.type = InputEvent::MouseDown; app.onInput(event);
            event.type = InputEvent::MouseUp; app.onInput(event);
            return true;
        }
        return false;
    };
    bar.onPageItem(1);
    if (!until([&] { return visible("Click an item to hide"); }) ||
        !tabSymbol("sf:xmark",false) || !tabSymbol("sf:checkmark",true) ||
        !visible("Click an item to hide")) return fail("Distraction controls or initially disabled Done button missing");
    pumpFor(200ms);
    if (!selectDistraction() || !until([&] { return visible("1 item hidden"); }))
        return fail("Distraction picker selection did not update the tab");
    if (!tabSymbol("sf:xmark",true) || !until([&] { return !visible("1 item hidden"); }))
        return fail("Distraction Cancel did not restore address controls");
    app.executeActiveTabJs("document.title=getComputedStyle(distractionFixture).display!=='none'?'Distraction restored':'Distraction hidden';");
    if (!until([&] { return bar.tabs[bar.selected].title == "Distraction restored"; })) return fail("Cancel did not restore the selected item");
    bar.onPageItem(1);
    if (!until([&] { return visible("Click an item to hide"); })) return fail("Distraction controls did not reopen");
    pumpFor(200ms);
    if (!selectDistraction() || !until([&] { return visible("1 item hidden"); }) || !tabSymbol("sf:checkmark",true))
        return fail("Distraction Done control did not commit a selection");
    if (!until([&] { return !visible("1 item hidden") && tabSymbol("sf:eye.slash",false); }))
        return fail("Committed distraction badge missing");
    bar.onPageItem(12);
    if (tabSymbol("sf:eye.slash",false)) return fail("Show Hidden Items did not clear the tab badge");
    app.executeActiveTabJs("distractionFixture.remove();document.title='Local test';");
    if (!until([&] { return bar.tabs[bar.selected].title == "Local test"; })) return fail("Distraction fixture cleanup failed");

    auto websiteSettingsScale = [&] {
        const auto frame = draw();
        std::array<float, 3> scales{};
        const std::array<std::string_view, 3> labels = {
            "Page Zoom:", "Stop Media with Sound", "Enable content blockers"
        };
        for (size_t i = 0; i < labels.size(); ++i)
            for (const auto& text : frame.texts)
                if (text.text == labels[i]) scales[i] = text.drawScale;
        return scales;
    };
    app.setWebsiteSettingsOpen(true);
    app.tick(.04f);
    const auto opening = websiteSettingsScale();
    if (opening[0] <= 0 || opening[0] >= 1 || opening[0] != opening[1] || opening[0] != opening[2])
        return fail("Website Settings labels, dropdowns and checkboxes did not bloom together");
    if (!until([&] { return std::abs(websiteSettingsScale()[0] - 1.f) < .001f; }))
        return fail("Website Settings did not finish opening");
    app.setWebsiteSettingsOpen(false);
    app.tick(.04f);
    const auto closing = websiteSettingsScale();
    if (closing[0] <= 0 || closing[0] >= 1 || closing[0] != closing[1] || closing[0] != closing[2])
        return fail("Website Settings controls did not retract together");
    if (!until([&] { return websiteSettingsScale()[0] == 0; }))
        return fail("Website Settings did not finish closing");

    auto deleteFromEditor = [&] {
        return hit("Edit") && until([&] { return visible("Notify Me") && visible("Delete"); }) &&
               hit("Delete") && waitForPanelClose();
    };
    // Hold the startup status query open across the first save. A save must
    // request authorization immediately when that query reports no decision.
    auto& notifications = app.notificationsForTesting();
    struct Permissions {
        int queries = 0, requests = 0;
        NotificationPermission status = NotificationPermission::NotDetermined;
        NotificationPermission decision = NotificationPermission::Authorized;
        NotifyService::PermissionResult startup;
    };
    auto permissions = std::make_shared<Permissions>();
    notifications.enableNativeNotifications(
        [permissions](NotifyService::PermissionResult reply) {
            if (++permissions->queries == 1) permissions->startup = std::move(reply);
            else reply(permissions->status, {});
        },
        [permissions](NotifyService::PermissionResult reply) {
            ++permissions->requests;
            permissions->status = permissions->decision;
            reply(permissions->status, {});
        });

    // Create an exact numeric condition using actual isolated-world CEF analysis.
    const std::string originalPrompt = "when the price drops below 50";
    bar.onPageItem(3);
    if (!visible("Notify Me") || visible("Delete")) return fail("Page menu did not open clean Notify Me setup");
    enterPrompt(originalPrompt);
    // Draw the actual sheet before keyboard submission as the platform does.
    draw();
    pumpFor(350ms);
    if (!hit("Done")) return fail("Done is missing");
    if (!until(choicesVisible) || !persisted().empty()) return fail("Done did not present a choice before saving");
    if (!configuredNotifyAI(app.aiProviderStore()) && (!hit("AI") || !choicesVisible()))
        return fail("AI could be selected without a configured provider");
    if (!hit("Local Parser")) return fail("Local Parser is missing");
    if (!until([&] { return persisted().size() == 1; })) return fail("Local page analysis did not save an alert");
    if (!permissions->startup || permissions->requests) return fail("Unexpected permission state before query completion");
    permissions->startup(NotificationPermission::NotDetermined, {});
    permissions->startup = {};
    if (permissions->requests != 1 || !notifications.deliveryAvailable())
        return fail("Saving an alert lost the permission request during startup");
    const auto original = persisted().front();
    if (!original.target || original.target->selector.empty() || original.target->tag != "p" ||
        !original.condition || original.condition->operation != NotifyOperation::below || original.condition->number != 50 ||
        original.wasMatching || original.previousDigest.empty() || original.prompt != originalPrompt || !original.isValid())
        return fail("Saved alert does not describe the price element and its baseline");
    if (!waitForPanelClose()) return fail("Saved confirmation did not close");

    const auto bannerTitle = "Notify Me: " + originalPrompt;
    if (!visible("sf:bell") || !visible(bannerTitle) || visible("sf:exclamationmark.bubble") || !visible("Edit") ||
        !visible(notifyNextCheckLabel(original.nextCheck, notificationTime())) || visible("Delete"))
        return fail("Notify banner is missing the prompt, next check or controls");
    const bool originalGlass = app.settingsStore().data().refractiveGlassToolbar;
    for (bool glass : {false, true}) {
        app.settingsStore().data().refractiveGlassToolbar = glass;
        const auto frame = draw();
        const auto edit = std::find_if(frame.texts.begin(), frame.texts.end(), [](const auto& t) { return t.text == "Edit"; });
        if (edit == frame.texts.end()) return fail("Missing banner Edit button");
        const float bottom = edit->y + NotifyBanner::kHeight * .5f;
        bool button = false, backdrop = false;
        for (const auto& g : frame.glassMain) {
            const auto& box = g.shapes[0];
            if (std::abs(box.cx - edit->x) < 1 && std::abs(box.cy - edit->y) < 1) button = true;
            if (!glass && g.toolbarSurface && std::abs(box.cy - box.hy) < 1 &&
                std::abs(box.cy + box.hy - bottom) < 1) backdrop = true;
        }
        if (glass) for (const auto& r : frame.toolbarReflections)
            if (r.mode == 0 && r.y == 0 && std::abs(r.h - bottom) < 1) backdrop = true;
        if (!backdrop) return fail("Notify Me did not share the toolbar surface");
        if (!button) return fail("Missing glass banner Edit button");
        for (const auto& r : frame.uiMainRects)
            if (r.w > frame.backdrop.viewportW * .8f && r.y < edit->y && r.y + r.h > edit->y && r.fillColor.w > .95f)
                return fail("Opaque banner obscured the toolbar backdrop");
    }
    app.settingsStore().data().refractiveGlassToolbar = originalGlass;
    // Native tab selection can present before the next application tick.
    const int alertTab = bar.selected;
    bar.newTab();
    const int plainTab = bar.selected;
    app.navigateActiveTab(url + "?no-alert=1");
    if (!until([&] { return !app.isActiveWebLoading() && bar.tabs[plainTab].address == url + "?no-alert=1"; }))
        return fail("Could not load second tab for banner switch");
    for (int i = 0; i < 2; ++i) {
        app.selectTab(alertTab);
        if (!visible(bannerTitle)) return fail("First frame omitted the incoming notification row");
        app.selectTab(plainTab);
        if (visible(bannerTitle)) return fail("First frame retained the outgoing notification row");
    }
    app.selectTab(alertTab);
    app.closeTab(plainTab);
    if (!until([&] { return bar.selected == alertTab && visible(bannerTitle); }))
        return fail("Switching back lost the saved alert");
    if (const char* path = std::getenv("SAFARIUM_NOTIFY_CAPTURE")) {
        auto frame = draw();
        if (!renderer.captureNextFrameToPNG(path) || !renderer.renderImmediate(frame, true))
            return fail("Could not capture the Notify Me banner");
    }
    auto leaveAndReturn = [&](const std::string& banner, bool staysVisible) {
        app.navigateActiveTab(url + "?other=1");
        if (!until([&] { return !app.isActiveWebLoading() && bar.tabs[bar.selected].address == url + "?other=1" &&
                                visible(banner) == staysVisible; })) return false;
        app.executeActiveTabJs("history.back()");
        return until([&] { return !app.isActiveWebLoading() && bar.tabs[bar.selected].address == url && visible(banner); });
    };
    if (!leaveAndReturn(bannerTitle, false)) return fail("Notify banner did not follow history navigation");
    app.executeActiveTabJs("history.replaceState(null, '', '?utm_source=return')");
    if (!until([&] { return bar.tabs[bar.selected].address == url + "?utm_source=return" && visible(bannerTitle); }))
        return fail("Tracking parameters hid the active alert");

    // Only one reminder per page is allowed, and the banner has no context menu.
    // Right-clicking the banner or clicking the bell icon must not open a menu.
    for (const auto& t : draw().texts)
        if (t.text == bannerTitle) pointer(InputEvent::ContextMenu, t.x, t.y);
    hit("sf:bell");
    if (visible("Hide Banner") || visible("Delete"))
        return fail("Banner unexpectedly opened a context menu");
    auto duplicate = original;
    duplicate.id.clear();
    duplicate.prompt = "Second alert";
    if (notifications.store.saveTask(duplicate, notificationTime()))
        return fail("Store allowed a second alert for the same page");
    if (!openMenu()) return fail("Page menu did not open with active alert");
    if (visible("Notify Me…") || !hit("Edit Notify Me…") ||
        !visible("Notify Me") || !visible("Delete")) return fail("Page menu did not open editor with Delete");
    // Pressing Delete and releasing outside must cancel cleanly without deleting.
    {
        const auto frame = draw();
        const auto del = std::find_if(frame.texts.begin(), frame.texts.end(), [](const auto& t) { return t.text == "Delete"; });
        if (del == frame.texts.end()) return fail("Missing editor Delete button");
        pointer(InputEvent::MouseDown, del->x, del->y);
        pointer(InputEvent::MouseMove, del->x + 120, del->y);
        pointer(InputEvent::MouseUp, del->x + 120, del->y);
        if (!visible("Notify Me") || persisted().size() != 1)
            return fail("Cancelled Delete press removed the alert");
    }
    enterPrompt("when the price drops below 60", true);
    draw(); key(KeyCode::Return);
    if (!chooseLocal()) return fail("Missing local choice on page menu edit");
    if (!until([&] {
        const auto tasks = persisted();
        return tasks.size() == 1 && tasks[0].id == original.id && tasks[0].condition &&
               tasks[0].condition->number == 60;
    }) || !waitForPanelClose() || permissions->requests != 1)
        return fail("Page menu added an alert, changed the wrong one or repeated permission");

    // Change the condition through the banner's Edit button, preserving the task identity.
    const std::string editedPrompt = "Notify me when the price drops below 100";
    if (!hit("Edit") || !visible("Notify Me")) return fail("Banner edit did not open the saved alert");
    enterPrompt(editedPrompt, true);
    draw();
    key(KeyCode::Return);
    if (!chooseLocal()) return fail("Missing local choice on banner edit");
    if (!until([&] {
        const auto rows = persisted();
        return rows.size() == 1 && rows.front().id == original.id && rows.front().condition && rows.front().condition->number == 100;
    })) return fail("Edited alert did not persist in place");
    const auto edited = persisted().front();
    if (edited.prompt != editedPrompt || !edited.wasMatching || edited.previousDigest != original.previousDigest)
        return fail("Editing failed to reevaluate the unchanged price baseline");
    if (!waitForPanelClose()) return fail("Edited confirmation did not close");

    // Cancel after submission, without pumping the CEF loop between Return and Escape.
    // A late callback must not overwrite the previously saved task.
    if (!hit("Edit") || !visible("Notify Me")) return fail("Edited alert could not be reopened");
    enterPrompt("Notify me when the price drops below 65", true);
    draw();
    key(KeyCode::Return);
    key(KeyCode::Escape);
    pumpFor(1200ms);
    auto rows = persisted();
    if (visible("Notify Me") || rows.size() != 1 || rows.front().id != edited.id ||
        rows.front().prompt != editedPrompt || !rows.front().condition || rows.front().condition->number != 100)
        return fail("Cancel before analysis completion changed the saved alert");
    if (!deleteFromEditor() || !persisted().empty()) return fail("Editor deletion did not clear the saved alert");
    if (visible("sf:bell") || visible("Notify Me: " + editedPrompt)) return fail("Deleted alert still has a banner");

    app.executeActiveTabJs("history.replaceState(null, '', location.pathname)");
    if (!until([&] { return bar.tabs[bar.selected].address == url; })) return fail("Fixture URL did not reset");

    // Cancel new setup too, exercising the no-existing-task completion path.
    bar.onPageItem(3);
    if (!visible("Notify Me")) return fail("New setup did not reopen after deletion");
    enterPrompt(originalPrompt);
    draw();
    key(KeyCode::Return);
    key(KeyCode::Escape);
    pumpFor(1200ms);
    if (!persisted().empty() || visible("Notify Me")) return fail("Cancelled new analysis saved a task");

    // Set up a separate service over the empty isolated store. Delivery is
    // injected, so the test never calls the operating system notification API.
    NotifyService service;
    struct StopService { NotifyService& service; ~StopService() { service.stop(); } } stop{service};
    auto oneOff = edited;
    oneOff.id.clear();
    const double now = notificationTime();
    oneOff.schedule.onceAt = now + 61;
    auto saved = service.store.saveTask(oneOff, now);
    if (!saved || !saved->schedule.isOneOff() || !saved->wasMatching)
        return fail("One-off setup failed");
    int delivered = 0;
    bool correctNotice = false;
    service.deliver = [&](const NotifyMeTask& task, const std::string& message) {
        ++delivered;
        correctNotice = task.id == saved->id && message == task.summary;
        return correctNotice;
    };
    const double due = now + 63;
    service.tick(due);
    pumpFor(600ms); // Let the muted background check tab load the fixture.
    // Hold the clock at its first scheduled poll and allow callbacks to run.
    // Even a matching first sample must not deliver until another stable read.
    const auto firstPollEnd = Clock::now() + 700ms;
    while (Clock::now() < firstPollEnd) {
        app.tick(.01f);
        service.tick(due + 1);
        if (delivered) return fail("Background check delivered before a second poll");
        std::this_thread::sleep_for(10ms);
    }
    const auto secondPollStart = Clock::now();
    if (!until([&] {
        service.tick(due + 2 + std::chrono::duration<double>(Clock::now() - secondPollStart).count());
        return delivered > 0;
    })) return fail("Stable background reads did not deliver the one-off notification");
    if (!correctNotice || delivered != 1 || service.store.taskForURL(url) || !persisted().empty())
        return fail("One-off delivery did not clean up the alert exactly once");
    // A later tick must not recheck a successfully delivered one-off alert.
    service.tick(due + 23);
    pumpFor(100ms);
    if (delivered != 1) return fail("Completed one-off alert delivered again");
    // Verify the actual CEF provider transport with an inert loopback model.
    const auto endpoint=url.substr(0,url.rfind('/'))+"/v1/chat/completions";
    std::string providerError;
    auto& providers=app.aiProviderStore();
    if(!providers.save(AIFeature::DescribedExtension,{AIProvider::Local,"fixture",endpoint},"",providerError)||
       !configuredNotifyAI(providers)||AIProviderStore::validateEndpoint(AIProvider::Local,"http://example.com/api"))
        return fail("Local model configuration or endpoint validation failed");
    bool providerDone=false;std::string answer,error;
    auto completion=AICompletion::start(providers,AIFeature::DescribedExtension,
        describedExtensionInput("Show a local stylesheet",std::string("example.test")),
        std::string(describedExtensionInstructions()),[&](std::string value,std::string message){
            answer=std::move(value);error=std::move(message);providerDone=true;
        });
    if(!until([&]{return providerDone;})||!error.empty()||
       !DescribedExtension::parse(answer,std::string("example.test"),&error))
        return fail("Live local model completion did not return a valid reviewed draft");
    permissions->status = NotificationPermission::NotDetermined;
    permissions->decision = NotificationPermission::Denied;
    // Set up the clock through the UI, then run two competing alerts against a ticking background page.
    bar.onPageItem(3);
    if (!visible("Notify Me")) return fail("Notify Me panel did not open for clock alert");
    enterPrompt("time in page hitting 10:17");
    draw(); key(KeyCode::Return);
    if (!until(choicesVisible) || !captureChoice("SAFARIUM_NOTIFY_CHOICE_CAPTURE") || !hit("Local Parser") ||
        !until([&] { return visible("Alert scheduled"); }))
        return fail("Clock alert unexpectedly delegated to AI");
    auto clocks = persisted();
    if (clocks.size() != 1 || clocks.front().aiDestination || !clocks.front().target ||
        clocks.front().target->selector != "#clock" || !clocks.front().condition ||
        clocks.front().condition->text != "10:17" || clocks.front().wasMatching)
        return fail("Clock alert did not bind to the displayed time");
    if (!waitForPanelClose() || permissions->requests != 2 || notifications.deliveryAvailable() ||
        notifications.permissionError().empty() || !visible(notifications.permissionError()))
        return fail("Saving did not request permission or display the denied state");
    permissions->status = NotificationPermission::Authorized;
    notifications.refreshNotificationPermission(false);
    if (!until([&] { return visible(notifyNextCheckLabel(clocks.front().nextCheck, notificationTime())); }) ||
        !deleteFromEditor() || !persisted().empty()) return fail("Clock setup cleanup failed");
    auto clock = clocks.front();
    clock.id.clear();
    clock.url = url + "?clock=live";
    clock.schedule = {1, NotifyFrequency::minutes};
    const double minute = std::floor(now / 60) * 60 + 60;
    auto other = clock;
    other.url = url + "?clock=other";
    other.condition->text = "19:09";
    other.summary = "Other clock";
    auto earlier = service.store.saveTask(other, minute - 43);
    clock.condition->text = "10:17:"; // Also exercise existing provider-generated rules.
    auto target = service.store.saveTask(clock, minute - 7);
    if (!earlier || !target || target->nextCheck != minute) return fail("Missed next minute boundary");
    delivered = 0;
    service.deliver = [&](const NotifyMeTask& task, const std::string& message) {
        ++delivered;
        correctNotice = task.id == target->id && message == target->summary;
        return correctNotice;
    };
    const auto started = Clock::now();
    if (!until([&] {
        service.tick(minute + std::chrono::duration<double>(Clock::now() - started).count());
        return delivered && !service.isBusy();
    }, 12000ms) || !correctNotice || delivered != 1) return fail("Ticking clock blocked or missed the matching alert");
    service.tick(minute + 30);
    if (service.isBusy() || delivered != 1 || !service.store.removeTask(earlier->id) ||
        !service.store.removeTask(target->id)) return fail("Clock alert repeated inside the same minute");
    // Only the open document shows the new time. Reloading this URL resets it to 10:16.
    app.executeActiveTabJs("document.querySelector('#clock').textContent='10:17:04'");
    clock.url = url;
    clock.prompt = "when the time in page hits 10:17 or above";
    clock.condition = NotifyCondition{NotifyOperation::atLeast, {}, 17};
    clock.target = NotifyTarget{"#faq", "span", ""};
    clock.wasMatching = true;
    target = service.store.saveTask(clock, minute - 7);
    if (!target || !service.store.load()) return fail("Could not reload legacy clock rule");
    target = service.store.tasks().front();
    delivered = 0;
    service.findOpenClock = [&](const std::string& requested, std::string& actual) -> WebTab* {
        const auto& slot = app.activeWebSlotForTesting();
        actual = slot.url;
        return requested == actual ? slot.tab.get() : nullptr;
    };
    if (!until([&] {
        service.tick(minute + 3);
        return delivered == 1 && !service.isBusy();
    }, 3000ms) || !correctNotice) return fail("Migrated alert missed the clock in the open document");
    if (!service.store.removeTask(target->id)) return fail("Could not remove migrated clock alert");
    service.findOpenClock = {};
    bar.onPageItem(3);
    if(!visible("Notify Me"))return fail("AI alert setup did not open");
    enterPrompt(originalPrompt); // The local parser could handle this, but the user chose AI.
    draw();key(KeyCode::Return);
    if (!until(choicesVisible) || !hit("AI"))
        return fail("AI page interpretation did not request consent");
    if(!until([&]{auto tasks=persisted();return tasks.size()==1&&tasks.front().aiDestination.has_value();}))
        return fail("AI interpretation did not save a reviewed notification");
    auto reviewed=persisted().front();
    if(reviewed.aiDestination->endpoint!=endpoint||!reviewed.priorEvidence||reviewed.priorEvidence->empty())
        return fail("AI notification did not bind its approved provider and evidence");
    if(notifyAIDisplayName(*reviewed.aiDestination).find("Local model (")!=0)
        return fail("notifyAIDisplayName did not include authority for local endpoint");
    if(!waitForPanelClose())return fail("AI notification panel did not auto-close after save");
    // Every submission offers a choice, including edits with an unchanged prompt.
    if(!hit("Edit")||!visible("Notify Me"))return fail("Banner Edit did not open AI alert");
    draw();key(KeyCode::Return);
    if (!until(choicesVisible) || !hit("AI") || !until([&]{return visible("Alert scheduled");}))
        return fail("Re-saving an unchanged AI alert skipped the choice");
    if(!waitForPanelClose())return fail("Re-saved AI alert panel did not close");
    // Switching NotifyMe provider to another endpoint must surface provider-changed warning in the banner.
    const auto otherEndpoint=url.substr(0,url.rfind('/'))+"/v1/other";
    if(!providers.save(AIFeature::NotifyMe,{AIProvider::Local,"fixture",otherEndpoint},"",providerError))
        return fail("Failed to switch NotifyMe provider for banner warning check");
    if(!until([&]{
        const auto dl=draw();
        return std::any_of(dl.texts.begin(),dl.texts.end(),[](const auto& t){
            return t.text.find("The AI provider changed")!=std::string::npos;
        });
    })) return fail("Notify banner did not warn when AI provider changed");
    if(!providers.useSharedSettings(providerError))return fail("Failed to restore shared AI settings");
    if (!hit("Edit") || !visible("Notify Me")) return fail("Cannot switch saved alert to local");
    draw(); key(KeyCode::Return);
    if (!chooseLocal() || !waitForPanelClose()) return fail("Cannot choose local on unchanged AI alert");
    const auto switched = persisted();
    if (switched.size() != 1 || switched[0].id != reviewed.id || switched[0].aiDestination ||
        !switched[0].condition || switched[0].condition->number != 50)
        return fail("Local choice kept the previously saved AI method");
    if(!deleteFromEditor()||!persisted().empty())return fail("AI notification cleanup failed");
    // Verify CLI argument separation (Describe Extension vs Notify Me) and friendly error formatting.
    {
        AIProviderConfiguration agyCfg{AIProvider::Antigravity,"gemini-4-neon-high","",""};
        auto agyExt=cliArgumentsFor(agyCfg,"{}","sys",false);
        auto agyNot=cliArgumentsFor(agyCfg,"{}","sys",true);
        auto hasFlag=[](const std::vector<std::string>& a,const std::string& f){
            return std::find(a.begin(),a.end(),f)!=a.end();
        };
        if(hasFlag(agyExt,"--sandbox")||hasFlag(agyExt,"--mode")||!hasFlag(agyNot,"--sandbox")||!hasFlag(agyNot,"--mode"))
            return fail("Antigravity CLI arguments did not separate notificationSetup from Describe Extension");
        AIProviderConfiguration codexCfg{AIProvider::Codex,"gpt-5","" ,"high"};
        auto codexExt=cliArgumentsFor(codexCfg,"{}","sys",false,"/tmp/last");
        auto codexNot=cliArgumentsFor(codexCfg,"{}","sys",true,"/tmp/last");
        if(hasFlag(codexExt,"--ignore-user-config")||!hasFlag(codexNot,"--ignore-user-config"))
            return fail("Codex CLI arguments did not separate notificationSetup from Describe Extension");
        if(formatCLIError(AIProvider::Codex,"Please sign in first","",1).find("Sign in to Codex")!=0||
           formatCLIError(AIProvider::ClaudeCode,"HTTP 429 rate limit","",1).find("Claude Code reached a rate or quota limit")!=0||
           formatCLIError(AIProvider::Antigravity,"warning: minor\nActual failure","",1)!="Antigravity failed: Actual failure")
            return fail("formatCLIError did not format friendly messages");
    }
    // Exercise the source Describe panel, provider-backed review and explicit package save.
    bar.onPageItem(2);
    if(!visible("Describe an Extension")||!hit("Describe something else…"))return fail("Describe extension entry point did not open");
    enterPrompt("Show a local stylesheet");
    if(!hit("Next")||!hit("Create"))return fail("Describe extension prompt progression failed");
    // Wait for the outgoing sheet to release its Cancel button before opening the editor.
    if(!until([&]{return visible("Reviewed fixture") && !visible("Cancel");}))return fail("Generation did not produce a visible review");
    if (!leaveAndReturn("Reviewed fixture", true)) return fail("Describe review banner lost during navigation");
    if(!hit("Edit")||!visible("Website Access"))return fail("Review editor did not open");
    // Deleting a preview draft must ask for confirmation first; cancelling preserves the editor & preview.
    if(!hit("Delete")||!until([&]{return visible("Delete Extension");}))
        return fail("Editor Delete did not present confirmation dialog");
    {
        const auto dl=draw();
        bool clicked=false;
        for(auto it=dl.texts.rbegin();it!=dl.texts.rend();++it){
            if(it->text!="Cancel")continue;
            auto ev=InputEvent::signal(InputEvent::MouseDown);
            ev.x=it->x;ev.y=it->y;app.onInput(ev);
            ev.type=InputEvent::MouseUp;app.onInput(ev);
            clicked=true;break;
        }
        if(!clicked||!until([&]{return !visible("Delete Extension");})||!visible("Website Access"))
            return fail("Cancelling Delete confirmation did not keep review editor open");
    }
    if(!hit("Cancel")||!until([&]{return !visible("Website Access");}))return fail("Review editor did not cancel");
    if(!hit("Save"))return fail("Review save control was not available");
    if(!until([&]{
        const auto& items=app.extensionStore().extensions();
        return std::any_of(items.begin(),items.end(),[](const auto& item){return item.name=="Reviewed fixture";});
    }))return fail("Explicitly saved generated fixture did not load into the profile");
    app.setSettingsTab(2);
    app.setSettingsSheetOpen(true);
    pumpFor(300ms);
    if (!hit("Manage Website Data…")) return fail("Website data settings control could not be clicked");
    if (!until([&]{ return visible("No stored website data"); }))
        return fail("Website data sheet failed to finish fetching the empty loopback profile");
    key(KeyCode::Escape);
    if (!until([&]{ return !visible("Manage Website Data"); }) || !app.isSettingsSheetOpen())
        return fail("Website data sheet dismissal did not return to settings");

    // Live end-to-end Settings -> Profiles delete dialog test: elastic translation, toolbar drag isolation, rebound, and confirm.
    app.setSettingsTab(11);
    pumpFor(200ms);
    if (!hit("Start Using Profiles")) return fail("Start Using Profiles button was not clickable");
    if (!until([&]{ return visible("Create Profile"); })) return fail("Create Profile modal did not open");
    enterPrompt("da");
    if (!hit("Create Profile")) return fail("Create Profile button was not clickable");
    if (!until([&]{ return !visible("Create Profile") && visible("da"); }))
        return fail("Creating profile da did not show it in Profiles list");
    if (!hit("da")) return fail("Could not select profile da");
    pumpFor(100ms);
    if (!hit("sf:minus")) return fail("Remove profile (-) button was not clickable");
    if (!until([&]{ return visible("Delete and Stop Using Profiles") && visible("Cancel"); }))
        return fail("Delete Profile confirmation modal did not open");
    pumpFor(300ms); // Settle open animation
    {
        const auto restDl = draw();
        auto findText = [](const DrawList& dl, const std::string& needle) -> const DrawList::TextCall* {
            for (auto it = dl.texts.rbegin(); it != dl.texts.rend(); ++it)
                if (it->text.find(needle) != std::string::npos) return &(*it);
            return nullptr;
        };
        const auto* restDelTxt = findText(restDl, "Delete and Stop Using Profiles");
        const auto* restHeadTxt = findText(restDl, "Are you sure you want to");
        if (!restDelTxt || !restHeadTxt || restDl.glassOverlay.empty())
            return fail("Delete Profile dialog did not emit glass surface and expected labels");
        const auto restGlass = restDl.glassOverlay.back().shapes[0];
        const float restDelX = restDelTxt->x;
        const float restDelScale = restDelTxt->drawScale;
        const Vec2 grab{restHeadTxt->x + 12.f, restHeadTxt->y};

        // 1. Horizontal drag right: glass and content must move together without changing scale.
        auto down = InputEvent::signal(InputEvent::MouseDown);
        down.x = grab.x; down.y = grab.y; app.onInput(down);
        auto move = InputEvent::signal(InputEvent::MouseMove);
        move.x = grab.x + 240.f; move.y = grab.y;
        app.onInput(move);
        for (int i = 0; i < 20; ++i) app.tick(1.f / 60.f);
        const auto dragDl = draw();
        const auto* dragDelTxt = findText(dragDl, "Delete and Stop Using Profiles");
        if (!dragDelTxt || dragDl.glassOverlay.empty())
            return fail("Delete Profile dialog disappeared while dragging");
        const auto dragGlass = dragDl.glassOverlay.back().shapes[0];
        auto sameSize = [&](const auto& glass) {
            return glass.stretchX == restGlass.stretchX && glass.stretchY == restGlass.stretchY &&
                   glass.hx == restGlass.hx && glass.hy == restGlass.hy && glass.scale == restGlass.scale;
        };
        if (dragGlass.cx <= restGlass.cx + 2.5f || !sameSize(dragGlass) ||
            std::abs((dragDelTxt->x - restDelX) - (dragGlass.cx - restGlass.cx)) > .1f ||
            dragDelTxt->drawScale != restDelScale || dragDelTxt->drawScaleY != restDelScale)
            return fail("Delete Profile dialog glass and content must move together at fixed size");

        // Release and verify controlled single rebound & settle.
        auto up = InputEvent::signal(InputEvent::MouseUp);
        up.x = move.x; up.y = move.y; app.onInput(up);
        float minDeltaX = 100.f;
        for (int i = 0; i < 90; ++i) {
            app.tick(1.f / 60.f);
            const auto stepDl = draw();
            if (!stepDl.glassOverlay.empty())
                minDeltaX = std::min(minDeltaX, stepDl.glassOverlay.back().shapes[0].cx - restGlass.cx);
        }
        if (!(minDeltaX < -0.08f && minDeltaX > -1.0f))
            return fail("Delete Profile dialog did not perform a controlled single rebound on release");
        const auto settledDl = draw();
        if (!visible("Delete and Stop Using Profiles") ||
            std::abs(settledDl.glassOverlay.back().shapes[0].cx - restGlass.cx) > 0.2f)
            return fail("Delete Profile dialog did not settle back to rest after release");

        // 2. Vertical drag straight up into the Settings toolbar region: toolbar must NOT swallow MouseMove/MouseUp.
        app.onInput(down);
        move.x = grab.x; move.y = 24.f;
        app.onInput(move);
        for (int i = 0; i < 20; ++i) app.tick(1.f / 60.f);
        const auto upDragDl = draw();
        if (upDragDl.glassOverlay.empty()) return fail("Delete Profile dialog disappeared during upward toolbar drag");
        const auto upGlass = upDragDl.glassOverlay.back().shapes[0];
        if (!(upGlass.cy < restGlass.cy - 2.0f) || !sameSize(upGlass))
            return fail("Delete Profile dialog did not move vertically at fixed size when dragged over toolbar");
        up.x = move.x; up.y = move.y; app.onInput(up);
        for (int i = 0; i < 90; ++i) app.tick(1.f / 60.f);
        const auto afterUpDl = draw();
        if (afterUpDl.glassOverlay.empty() || std::abs(afterUpDl.glassOverlay.back().shapes[0].cy - restGlass.cy) > 0.2f)
            return fail("Delete Profile dialog did not release cleanly over toolbar");

        // Confirm delete: closes dialog and returns to onboarding empty state.
        if (!hit("Delete and Stop Using Profiles"))
            return fail("Delete and Stop Using Profiles button could not be clicked");
        if (!until([&]{ return !visible("Delete and Stop Using Profiles") && visible("Start Using Profiles"); }))
            return fail("Confirming Delete and Stop Using Profiles did not remove profile and exit Profiles mode");
    }
    app.setSettingsSheetOpen(false);
    std::cout << "Notify Me live: banner navigation, analysis, editing, cancellation, deletion, one-off and ticking clock delivery passed\n";
    return 0;
}
