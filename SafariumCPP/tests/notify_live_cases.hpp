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
    if (!NotifyMeStore().tasksForURL(url).empty()) return fail("Fixture profile already contains alerts");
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
    auto persisted = [&] { return NotifyMeStore().tasksForURL(url); };
    auto waitForPanelClose = [&] { return until([&] { return !visible("Notify Me"); }); };

    app.navigateActiveTab(url);
    if (!until([&] { return !app.isActiveWebLoading() && bar.tabs[bar.selected].title == "Local test"; }))
        return fail("Loopback document did not finish loading");
    pumpFor(400ms);
    if (!bar.onPageItem) return fail("Page menu dispatch is unavailable");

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
    if (!visible("Click an item to hide") || !tabSymbol("sf:xmark",false) || !tabSymbol("sf:checkmark",true) ||
        !visible("Click an item to hide")) return fail("Distraction controls or initially disabled Done button missing");
    pumpFor(200ms);
    if (!selectDistraction() || !until([&] { return visible("1 item hidden"); }))
        return fail("Distraction picker selection did not update the tab");
    if (!tabSymbol("sf:xmark",true) || visible("1 item hidden")) return fail("Distraction Cancel did not restore address controls");
    app.executeActiveTabJs("document.title=getComputedStyle(distractionFixture).display!=='none'?'Distraction restored':'Distraction hidden';");
    if (!until([&] { return bar.tabs[bar.selected].title == "Distraction restored"; })) return fail("Cancel did not restore the selected item");
    bar.onPageItem(1);
    pumpFor(200ms);
    if (!selectDistraction() || !until([&] { return visible("1 item hidden"); }) || !tabSymbol("sf:checkmark",true))
        return fail("Distraction Done control did not commit a selection");
    if (visible("1 item hidden") || !tabSymbol("sf:eye.slash",false)) return fail("Committed distraction badge missing");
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

    // Create an exact numeric condition using actual isolated-world CEF analysis.
    const std::string originalPrompt = "Notify me when the price drops below 50";
    bar.onPageItem(3);
    if (!visible("Notify Me")) return fail("Page menu did not open Notify Me");
    enterPrompt(originalPrompt);
    // Draw the actual sheet before keyboard submission as the platform does.
    draw();
    key(KeyCode::Return);
    if (!until([&] { return persisted().size() == 1; })) return fail("Local page analysis did not save an alert");
    const auto original = persisted().front();
    if (!original.target || original.target->selector.empty() || original.target->tag != "p" ||
        !original.condition || original.condition->operation != NotifyOperation::below || original.condition->number != 50 ||
        original.wasMatching || original.previousDigest.empty() || original.prompt != originalPrompt || !original.isValid())
        return fail("Saved alert does not describe the price element and its baseline");
    if (!waitForPanelClose()) return fail("Saved confirmation did not close");

    // Change the condition through the banner's Edit button, preserving the task identity.
    const std::string editedPrompt = "Notify me when the price drops below 100";
    if (!hit("Edit") || !visible("Notify Me")) return fail("Banner edit did not open the saved alert");
    enterPrompt(editedPrompt, true);
    draw();
    key(KeyCode::Return);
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
    if (!hit("Delete") || !persisted().empty()) return fail("Banner deletion did not clear the saved alert");
    if (visible("Delete")) return fail("Deleted alert still has a banner");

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
    if (!correctNotice || delivered != 1 || !service.store.tasksForURL(url).empty() || !persisted().empty())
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
    // Deterministic prompt ("time hits 00:30") must run locally without requesting AI consent even when AI is configured.
    bar.onPageItem(3);
    if(!visible("Notify Me"))return fail("Notify Me panel did not open for local time-target check");
    enterPrompt("time hits 00:30");
    draw();key(KeyCode::Return);
    if(!until([&]{return visible("Alert scheduled");})||visible("Allow AI to check this alert?"))
        return fail("Deterministic prompt (time hits 00:30) unexpectedly delegated to AI");
    {
        auto tasks=persisted();
        if(tasks.size()!=1||tasks.front().aiDestination.has_value()||
           !tasks.front().condition||tasks.front().condition->operation!=NotifyOperation::contains||
           tasks.front().condition->text!=std::optional<std::string>("00:30"))
            return fail("Deterministic time-target alert did not persist as local contains 00:30 check");
    }
    if(!waitForPanelClose())return fail("Local time-target alert panel did not auto-close after save");
    if(!hit("Delete")||!persisted().empty())return fail("Failed to clean up local time-target alert");
    bar.onPageItem(3);
    if(!visible("Notify Me"))return fail("AI alert setup did not open");
    enterPrompt("Notify me when the listing looks appealing");
    draw();key(KeyCode::Return);
    if(!until([&]{return visible("Allow AI to check this alert?");})||!hit("Allow"))
        return fail("AI page interpretation did not request consent");
    if(!until([&]{auto tasks=persisted();return tasks.size()==1&&tasks.front().aiDestination.has_value();}))
        return fail("AI interpretation did not save a reviewed notification");
    auto reviewed=persisted().front();
    if(reviewed.aiDestination->endpoint!=endpoint||!reviewed.priorEvidence||reviewed.priorEvidence->empty())
        return fail("AI notification did not bind its approved provider and evidence");
    if(notifyAIDisplayName(*reviewed.aiDestination).find("Local model (")!=0)
        return fail("notifyAIDisplayName did not include authority for local endpoint");
    if(!waitForPanelClose())return fail("AI notification panel did not auto-close after save");
    // Editing an existing AI alert with the same prompt & same provider must save without re-asking consent.
    if(!hit("Edit")||!visible("Notify Me"))return fail("Banner Edit did not open AI alert");
    draw();key(KeyCode::Return);
    if(!until([&]{return visible("Alert scheduled");})||visible("Allow AI to check this alert?"))
        return fail("Re-saving unchanged AI alert unexpectedly requested consent again");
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
    if(!hit("Delete")||!persisted().empty())return fail("AI notification cleanup failed");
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

    // Live end-to-end Settings -> Profiles delete dialog test: elastic drag stretch, toolbar drag isolation, rebound, and confirm.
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

        // 1. Horizontal drag right: glass and content must shift right and stretch X / squash Y together.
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
        if (!(dragGlass.cx > restGlass.cx + 2.5f) || !(dragGlass.stretchX > 1.012f) || !(dragGlass.stretchY < 0.992f) ||
            !(dragDelTxt->x > restDelX + 2.5f) || !(dragDelTxt->drawScale > restDelScale * 1.012f) ||
            !(dragDelTxt->drawScaleY > 0.f && dragDelTxt->drawScaleY < 0.992f))
            return fail("Delete Profile dialog glass and content did not translate/stretch together on horizontal drag");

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
        if (!(upGlass.cy < restGlass.cy - 2.0f) || !(upGlass.stretchY > 1.01f) || !(upGlass.stretchX < 0.994f))
            return fail("Delete Profile dialog did not stay captured and stretch vertically when dragged over toolbar");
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
    std::cout << "Notify Me live: local analysis, edit, cancelled analysis, deletion, stable reads, and one-off delivery passed\n";
    return 0;
}
