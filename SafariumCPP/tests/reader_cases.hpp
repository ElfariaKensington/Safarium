#pragma once

#include "page_tool_cases.hpp"
#include "reader_session.hpp"
#include <memory>

namespace safarium {

inline int exerciseReader(SafariumApp& app, lg::Renderer& renderer, const std::string& fixture) {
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

    auto& bar = app.toolbar();
    auto draw = [&] { lg::DrawList frame; app.buildDrawList(frame, renderer); return frame; };
    auto pointer = [&](lg::InputEvent::Type type, lg::Vec2 at) {
        auto event = lg::InputEvent::signal(type);
        event.x = at.x; event.y = at.y;
        app.onInput(event);
    };
    auto pageButton = [&] {
        draw();
        const auto tab = bar.captureVisualTabRects().at(bar.selected);
        const bool trailing = bar.tabLayout == "compact";
        return lg::Vec2{trailing ? tab.right() - 20.f : tab.x + 20.f, tab.center().y};
    };
    auto holdPage = [&] {
        const auto at = pageButton();
        pointer(lg::InputEvent::MouseMove, at);
        pointer(lg::InputEvent::MouseDown, at);
        for (int i = 0; i < 40; ++i) pump();
        return at;
    };
    // Exercise the real Page menu and the rendered press state before
    // verifying that release actually opens the isolated Reader document.
    auto pressShowReader = [&] {
        const auto button = pageButton();
        for (auto type : {lg::InputEvent::MouseMove, lg::InputEvent::MouseDown, lg::InputEvent::MouseUp})
            pointer(type, button);
        if (!bar.menuOpen()) return false;
        delay(350ms);
        const auto menu = draw();
        for (const auto& label : menu.texts) {
            if (label.text != "Show Reader") continue;
            lg::Vec2 at{label.x + 8.f, label.y};
            pointer(lg::InputEvent::MouseDown, at);
            const auto pressed = draw();
            bool dimmed = false;
            for (const auto& text : pressed.texts)
                if (text.text == label.text && text.color.w < label.color.w) dimmed = true;
            if (!dimmed || app.isReaderModeActive() || !bar.menuOpen()) return false;
            pointer(lg::InputEvent::MouseMove, {10, 900});
            pointer(lg::InputEvent::MouseUp, {10, 900});
            if (app.isReaderModeActive() || !bar.menuOpen()) return false;
            pointer(lg::InputEvent::MouseDown, at);
            pointer(lg::InputEvent::MouseUp, at);
            return !bar.menuOpen();
        }
        return false;
    };
    app.navigateActiveTab(root + "/reader");
    if (!wait([&]{return !app.isActiveWebLoading() && app.isReaderModeAvailable();}, 10s))
        return fail("Reader did not become available");
    if (!evaluate(R"JS((()=>{
        document.querySelector('article').insertAdjacentHTML('beforeend',
          '<details open><summary><h3>Survey</h3></summary>Twelve <em>pools</em> observed.' +
          '<p>Three were empty.</p>One more at dusk.</details>' +
          '<details><summary>Day two</summary><span>A starfish returned.</span></details>' +
          '<table><tbody hidden><tr><td>Hidden content A</td></tr></tbody><tbody>' +
          '<tr hidden><td>Hidden content B</td></tr><tr><th colspan="2">Counts</th></tr>' +
          '<tr><td rowspan="2">Fish</td><td>3</td><td style="display:none">Hidden content C</td></tr>' +
          '<tr><td>5</td></tr></tbody></table>');
        return true;
    })())JS", false).asBool()) return fail("Could not add disclosure and table fixtures");
    if (!pressShowReader()) return fail("Show Reader press, drag-off or release failed");
    if (!opened()) return fail("Article did not open");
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
        layout.aval[7].asInt() != 58 || layout.aval[8].sval != "Look closely" || layout.aval[9].asInt() != 3)
        return fail("Site styling, numbering or geometry leaked into Reader");
    if (!evaluate(R"JS((()=>{
        const thread=window.__safariumReader.article.querySelector('details');
        return thread.open && thread.querySelector('summary').textContent==='Field notes' &&
               thread.querySelector('p').textContent==='A crab hid beneath the rocks.' &&
               thread.querySelector('pre').textContent==='const count = 2;';
    })())JS").asBool()) return fail("Reader leaked scripts or lost visible comment text");
    if (!evaluate(R"JS((()=>{
        const a=window.__safariumReader.article, [,survey,day]=a.querySelectorAll('details');
        const table=a.querySelector('table');
        return survey.open && survey.querySelector('summary').textContent==='Survey' &&
            [...survey.querySelectorAll('p')].map(p=>p.textContent).join('|')===
                'Twelve pools observed.|Three were empty.|One more at dusk.' &&
            survey.querySelector('em').textContent==='pools' && !day.open &&
            day.querySelector('p').textContent==='A starfish returned.' &&
            table.textContent==='CountsFish35' && table.rows.length===3 &&
            table.querySelector('th').colSpan===2 && table.querySelector('td').rowSpan===2;
    })())JS").asBool()) return fail("Reader lost disclosure contents, table spans or hidden-cell filtering");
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
    // A same-document replacement can race with the sheet's exit animation.
    if (!evaluate("document.querySelector('article h1').textContent='Tides in winter'; true", false).asBool() ||
        app.toggleReaderMode() || !app.toggleReaderMode() || !opened() ||
        !evaluate(R"JS((()=>{
            const a=window.__safariumReader.article;
            return document.querySelectorAll('#safarium-reader-overlay').length===1 &&
                a.querySelector('h1').textContent==='Tides in winter' &&
                a.querySelector('button span').textContent==='Summarize' &&
                !a.querySelector('[role=status]').textContent;
        })())JS").asBool()) return fail("A quick Reader reopen retained a stale article or its summary");
    if (!evaluate("document.querySelector('article h1').textContent='Exploring a tide pool'; true", false).asBool())
        return fail("Could not restore the original article title");
    auto removed = [&]{
        return evaluate("!document.querySelector('#safarium-reader-overlay') && "
                        "document.documentElement.style.overflowY==='auto' && "
                        "document.documentElement.style.getPropertyPriority('overflow-y')==='important'", false).asBool();
    };
    const auto originalLayout = bar.tabLayout;
    app.settingsStore().data().tabLayout = "separate";
    if (!wait([&]{ return bar.tabLayout == "separate"; }, 1s)) return fail("Missing separate address field");
    const auto closeAt = holdPage();
    if (app.isReaderModeActive() || bar.menuOpen() || !wait(removed, 3s))
        return fail("Holding the active Reader icon did not close the sheet before release");
    pointer(lg::InputEvent::MouseUp, closeAt);
    if (bar.menuOpen() || app.isReaderModeActive() || bar.capturesPointer())
        return fail("Releasing the Reader icon opened a menu or retained the press");
    app.settingsStore().data().tabLayout = "vertical";
    if (!wait([&]{ return bar.tabLayout == "vertical"; }, 1s)) return fail("Missing vertical address field");
    const auto held = holdPage();
    if (bar.menuOpen() || !opened() || !app.isReaderModeActive())
        return fail("Holding Page did not open Reader before release");
    pointer(lg::InputEvent::MouseUp, held);
    if (bar.menuOpen() || !app.isReaderModeActive() || !click() || !label("Summarizing… Cancel"))
        return fail("Release interrupted Reader or opened the Page menu");
    delay(200ms);
    app.settingsStore().data().tabLayout = originalLayout;
    const auto host = BrowserSettingsStore::normalizeHost(root);
    auto settings = app.settingsStore().siteSettingsForHost(host);
    settings.readerAuto = true;
    app.settingsStore().setSiteSettingsForHost(host, settings);
    app.navigateActiveTab(fixture);
    if (app.isReaderModeAvailable() || app.toggleReaderMode()) return fail("Navigation reused the old article");
    if (!wait([&]{return !app.isActiveWebLoading() && !slot().reader && !app.isReaderModeActive() &&
                         app.toolbar().tabs[app.toolbar().selected].title == "Local test";}, 6s))
        return fail("Navigation kept a running summary");
    delay(1600ms);
    if (!evaluate("!document.querySelector('#safarium-reader-overlay') && document.title==='Local test'", false).asBool())
        return fail("Old reply changed a new document");
    auto readerShortcut = [&] {
        auto shortcut = lg::InputEvent::signal(lg::InputEvent::KeyDown);
        shortcut.cmd = shortcut.shift = true;
        shortcut.ch = 'r';
        app.onInput(shortcut);
    };
    auto unsupported = [&] {
        if (app.isReaderModeAvailable() || app.isReaderModeActive() || slot().reader) return false;
        const auto at = holdPage();
        if (slot().reader || bar.menuOpen()) return false;
        pointer(lg::InputEvent::MouseUp, at);
        if (!bar.menuOpen()) return false;
        for (const auto& item : bar.pageItems)
            if (item.id == 14 && (!item.hidden || item.enabled)) return false;
        bar.closeMenu();
        bar.onPageItem(14);
        if (slot().reader || app.toggleReaderMode()) return false;
        readerShortcut();
        return !slot().reader && !app.isReaderModeActive() && !bar.tabs[bar.selected].readerActive;
    };
    if (!unsupported()) return fail("Non-article allowed Reader");
    app.navigateActiveTab(root + "/reader-error");
    if (!wait([&]{return !app.isActiveWebLoading() && bar.tabs[bar.selected].title == "Local article";}, 6s) ||
        !unsupported()) return fail("HTTP error page with article markup allowed Reader");
    app.navigateActiveTab(root + "/reader");
    if (!opened() || !app.isReaderModeActive()) return fail("Automatic Reader did not open a supported article");
    settings.readerAuto = false;
    app.settingsStore().setSiteSettingsForHost(host, settings);
    readerShortcut();
    if (app.isReaderModeActive() || !wait(removed, 3s)) return fail("Reader shortcut did not close the article");
    readerShortcut();
    if (!opened() || !app.isReaderModeActive()) return fail("Reader shortcut did not reopen the article");
    if (app.toggleReaderMode() || !wait(removed, 3s)) return fail("Could not exit Reader after shortcut");
    if (!evaluate("document.querySelector('article').remove(); true", false).asBool())
        return fail("Could not remove the live article");
    const auto stale = holdPage();
    pointer(lg::InputEvent::MouseUp, stale);
    if (app.isReaderModeActive() || !wait([&]{return !slot().reader;}, 3s) ||
        app.isReaderModeAvailable() || bar.menuOpen() ||
        !evaluate("!document.querySelector('#safarium-reader-overlay')", false).asBool())
        return fail("A stale availability result activated Reader");
    app.navigateActiveTab(fixture);
    if (!wait([&]{return !app.isActiveWebLoading() && bar.tabs[bar.selected].title == "Local test";}, 6s))
        return fail("Could not leave the changed document");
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
