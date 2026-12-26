#pragma once

#include "page_tool_cases.hpp"
#include "reader_session.hpp"
#include <memory>

namespace safarium {

inline int exerciseReader(SafariumApp& app, const std::string& fixture) {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    auto fail = [](const char* text) { std::cerr << "Reader: " << text << '\n'; return 1; };
    if (!std::getenv("SAFARIUM_PROFILE_DIR") || !AIProviderStore::validateEndpoint(AIProvider::Local, fixture))
        return fail("Missing local fixture");
    const auto root = fixture.substr(0, fixture.rfind('/'));
    const auto endpoint = root + "/v1/chat/completions";
    std::string error;
    auto& providers = app.aiProviderStore();
    if (!providers.save(AIFeature::DescribedExtension, {AIProvider::Local,"fixture",endpoint}, "", error) ||
        providers.configuration(AIFeature::Reader).endpoint != endpoint)
        return fail("Could not select the local AI fixture");

    app.setViewport(1028, 1122);
    app.setDarkMode(false, true);
    auto pump = [&] { app.tick(.01f); pumpTestPage(); };
    auto wait = [&](auto condition, auto timeout) {
        const auto limit = Clock::now() + timeout;
        while (Clock::now() < limit) {
            pump();
            if (condition()) return true;
        }
        return false;
    };
    auto delay = [&](auto duration) { wait([]{return false;}, duration); };
    auto slot = [&]() -> const auto& { return app.activeWebSlotForTesting(); };
    auto evaluate = [&](const std::string& script, bool isolated = true) {
        Json params;
        if (isolated) {
            if (!slot().reader || slot().reader->context() <= 0) return Json{};
            params["contextId"] = slot().reader->context();
        }
        params["expression"] = script;
        params["returnByValue"] = true;
        auto reply = std::make_shared<Json>();
        slot().tab->requestPageInfo("Runtime.evaluate", params, [reply](Json value) { *reply = std::move(value); });
        wait([&]{return reply->has("result");}, 2s);
        return reply->get("result").get("value");
    };
    auto opened = [&] {
        return wait([&]{return evaluate("window.__safariumReader?.overlay.dataset.srState").sval == "open";}, 6s);
    };
    auto label = [&](const char* expected) {
        return wait([&]{return evaluate("window.__safariumReader.article.querySelector('button span').textContent").sval ==
                               expected;}, 4s);
    };
    auto click = [&] {
        auto point = evaluate(R"JS((()=>{const r=window.__safariumReader.article.querySelector('button').getBoundingClientRect();
            return {x:Math.round(r.x+r.width/2),y:Math.round(r.y+r.height/2)}})())JS");
        if (!point.has("x")) return false;
        point["button"] = "left";
        point["clickCount"] = 1;
        for (const char* type : {"mousePressed","mouseReleased"}) {
            point["type"] = type;
            slot().tab->requestPageInfo("Input.dispatchMouseEvent", point, [](Json){});
        }
        return true;
    };

    app.navigateActiveTab(root + "/reader");
    if (!wait([&]{return !app.isActiveWebLoading() && app.isReaderModeAvailable();}, 10s) ||
        !app.toggleReaderMode() || !opened()) return fail("Article did not open");
    auto layout = evaluate(R"JS((()=>{
        const r=window.__safariumReader, a=r.article, sheet=a.parentNode.getBoundingClientRect();
        const p=getComputedStyle(a.querySelector('p')), title=getComputedStyle(a.querySelector('h1'));
        return [sheet.width,sheet.top,a.getBoundingClientRect().width,p.fontSize,p.lineHeight,
                title.fontSize,title.color,a.querySelector('button').offsetHeight,
                a.querySelector('li').textContent,a.querySelectorAll('details').length];
    })())JS");
    std::cout << "Reader layout " << layout.dump(-1) << '\n';
    if (layout.aval.size() != 10 || layout.aval[0].asInt() != 788 || layout.aval[1].asInt() != 22 ||
        layout.aval[2].asInt() != 648 || layout.aval[3].sval != "18px" || layout.aval[4].sval != "29px" ||
        layout.aval[5].sval != "36px" || layout.aval[6].sval != "rgb(26, 26, 26)" ||
        layout.aval[7].asInt() != 58 || layout.aval[8].sval != "Look closely" || layout.aval[9].asInt() != 1)
        return fail("Site styling, numbering or geometry leaked into Reader");
    if (!evaluate("!window.__safariumReader && !document.querySelector('#safarium-reader-scroll').shadowRoot",
                  false).asBool()) return fail("The site can see Reader internals");
    app.setDarkMode(true, true);
    if (!wait([&]{return evaluate("window.__safariumReader.overlay.dataset.srTheme").sval == "black";}, 2s))
        return fail("Reader ignored appearance change");
    app.setReaderTheme("sepia");
    app.setReaderFont("georgia");
    app.setDarkMode(false, true);
    if (!evaluate("window.__safariumReader.overlay.dataset.srTheme==='sepia' && "
                  "getComputedStyle(window.__safariumReader.article).fontFamily.includes('Georgia')").asBool())
        return fail("Custom theme or font was lost");
    evaluate("window.__safariumReader.article.querySelector('button').click()");
    delay(2200ms); // Longer than a normal page-info timeout.
    if (!label("Summarize")) return fail("Synthetic page click started a summary");
    if (!click() || !label("Try Again")) return fail("Provider error was not retryable");
    if (!click() || !label("Summarizing… Cancel")) return fail("Retry did not start");
    delay(200ms);
    if (!click() || !label("Summarize")) return fail("Cancel did not restore the button");
    if (!click() || !label("Summary")) return fail("Missing summary");
    delay(1600ms); // A canceled response must not overwrite the newer result.
    if (!evaluate(R"JS((()=>{const el=window.__safariumReader.article.querySelector('[role=status]');
        return el.textContent==='The tide receded. <b>Text only</b>' && !el.children.length && !el.hidden})())JS").asBool())
        return fail("Summary was replaced or parsed as markup");
    if (!click() || !wait([&]{return evaluate("window.__safariumReader.article.querySelector('[role=status]').hidden").asBool();}, 2s))
        return fail("Summary did not collapse");
    auto removed = [&]{
        return evaluate("!document.querySelector('#safarium-reader-overlay') && "
                        "document.documentElement.style.overflowY==='auto' && "
                        "document.documentElement.style.getPropertyPriority('overflow-y')==='important'", false).asBool();
    };
    if (app.toggleReaderMode() || !wait(removed, 3s)) return fail("Exit did not restore document scrolling");
    if (!app.toggleReaderMode() || !opened() || !click() || !label("Summarizing… Cancel"))
        return fail("Could not reopen Reader");
    delay(200ms);
    app.navigateActiveTab(fixture);
    if (!wait([&]{return !app.isActiveWebLoading() && !slot().reader && !app.isReaderModeActive() &&
                         app.toolbar().tabs[app.toolbar().selected].title == "Local test";}, 6s))
        return fail("Navigation kept a running summary");
    delay(1600ms);
    if (!evaluate("!document.querySelector('#safarium-reader-overlay') && document.title==='Local test'", false).asBool())
        return fail("Old reply changed a new document");
    app.navigateActiveTab(root + "/reader");
    if (!wait([&]{return !app.isActiveWebLoading() && app.isReaderModeAvailable();}, 10s) ||
        !app.toggleReaderMode()) return fail("Could not reopen the article");
    // Moving a tab replaces all callbacks owned by the previous window
    // while the document and its isolated world stay alive.
    slot().tab->setCallbacks({});
    if (!opened()) return fail("Changing window callbacks lost the Reader request");
    if (app.toggleReaderMode() || !wait(removed, 3s)) return fail("Moved Reader did not close");
    return 0;
}
} // namespace safarium
