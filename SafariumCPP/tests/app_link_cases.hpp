#pragma once
#include "page_tool_cases.hpp"

namespace safarium {

// Use real Chromium navigations and browser UI, but never launch an installed
// application or send a real authorization response during test runs.
inline int exerciseAppLinks(SafariumApp& app, lg::Renderer& renderer, const std::string& source) {
    using namespace std::chrono_literals;
    if (!source.starts_with("http://127.0.0.1:")) return 1;
    auto fail = [](const char* message) { std::cerr << "App links: " << message << '\n'; return 1; };
    for (auto internal : {"HTTPS://example.com", "file:///a", "javascript:test", "about:blank",
                          "safarium://history", "chrome-extension://a/b", "data:text/plain,test",
                          "view-source:https://example.com", "x:/local", "bad scheme:foo", "app:test\nmore"})
        if (!appLinkScheme(internal).empty()) return fail("Internal or malformed URL offered to another app");
    if (appLinkScheme("Custom+App:test") != "custom+app") return fail("Custom scheme normalization failed");

    const std::string link = "fixture-app://connector/oauth_callback?state=return-marker%2B1&scope=a%20b#done";
    auto opened = std::make_shared<std::vector<std::string>>();
    app.browserProfile()->appLinkResolver = [opened](const std::string& scheme,
                                                   const std::string& url) -> std::optional<AppLinkTarget> {
        if (scheme != "fixture-app") return {};
        return AppLinkTarget{"Fixture", [opened, url] { opened->push_back(url); return true; }};
    };
    app.setViewport(1000, 720);
    app.openInitialTabs(false);
    auto& bar = app.toolbar();
    lg::DrawList frame;
    auto tick = [&] {
        app.tick(1.f / 120.f);
        frame.clear();
        app.buildDrawList(frame, renderer);
        pumpTestPage();
    };
    auto waitFor = [&](auto check) {
        auto limit = std::chrono::steady_clock::now() + 20s;
        do {
            tick();
            if (check()) return true;
        } while (std::chrono::steady_clock::now() < limit);
        return false;
    };
    auto prompt = [&] {
        for (const auto& item : frame.texts) if (item.text == "Open Fixture?") return true;
        return false;
    };
    auto unchanged = [&] {
        return bar.tabs.size() == 1 && bar.tabs.front().address == source &&
               !app.isActiveWebLoading() && app.hasActiveWebFrame();
    };
    auto key = [&](int code) {
        auto event = lg::InputEvent::signal(lg::InputEvent::KeyDown);
        event.keyCode = code;
        app.onInput(event);
    };
    app.navigateActiveTab(source);
    if (!waitFor([&] { return unchanged() && bar.tabs.front().title == "Local test"; }))
        return fail("Could not load source page");
#ifdef __APPLE__
    // OAuth providers often open a blank window before assigning the sign-in URL.
    Json args;
    args["userGesture"] = true;
    args["expression"] = R"JS((() => {
        const child = window.open('', 'signin', 'popup,width=440,height=500');
        if (!child) { document.title = 'blocked'; return; }
        child.location = '/index.html?signin';
        const timer = setInterval(() => {
            if (child.closed) {
                clearInterval(timer);
                document.title = 'popup closed';
            } else if (child.location.search === '?signin' && child.document.readyState === 'complete') {
                if (child.opener === window && child.innerWidth === 440 && child.innerHeight === 500)
                    child.close();
            }
        }, 25);
    })())JS";
    app.activeWebSlotForTesting().tab->requestPageInfo("Runtime.evaluate", args, [](Json) {});
    if (!waitFor([&] { return unchanged() && bar.tabs.front().title == "popup closed"; }))
        return fail("Sign-in popup lost its opener, size or close behavior");
#endif
    app.executeActiveTabJs("window.originalDocument = true; location.href = '/app-link'");
    if (!waitFor(prompt)) return fail("Server redirect did not ask before opening the app");
    for (const auto& item : frame.texts)
        if (item.text.find("return-marker") != std::string::npos) return fail("Callback shown in browser UI");
    if (!opened->empty()) return fail("Redirect launched without permission");
    key(lg::KeyCode::Escape);
    if (!waitFor([&] { return !prompt() && unchanged(); }) || !opened->empty())
        return fail("Cancel changed the source tab or launched the app");
    app.executeActiveTabJs("location.href = '" + link + "'");
    if (!waitFor(prompt) || !opened->empty()) return fail("Script redirect did not wait for confirmation");
    key(lg::KeyCode::Return);
    if (!waitFor([&] { return !prompt() && unchanged(); }) || *opened != std::vector<std::string>{link})
        return fail("Open did not deliver the exact URL once");

    bar.focusAddress();
    auto paste = lg::InputEvent::signal(lg::InputEvent::KeyDown);
    paste.text = link;
    app.onInput(paste);
    key(lg::KeyCode::Return);
    if (!waitFor(prompt)) return fail("Address entry did not prompt");
    key(lg::KeyCode::Escape);
    if (!waitFor([&] { return !prompt() && unchanged(); })) return fail("Address entry replaced the source URL");
    if (bar.editing()) return fail("Address entry left the callback open for editing after Cancel");
    for (int i = 0; i < 40; ++i) tick();
    for (const auto& item : frame.texts)
        if (item.text.find("return-marker") != std::string::npos) return fail("Address entry left the callback visible");
    app.executeActiveTabJs("const child = document.createElement('iframe'); child.src = '" + link +
                           "'; document.body.append(child); document.title = window.originalDocument ? 'alive' : 'lost'");
    if (!waitFor([&] { return bar.tabs.front().title == "alive"; })) return fail("Original document was lost");
    for (int i = 0; i < 35; ++i) tick();
    if (prompt() || opened->size() != 1 || !unchanged()) return fail("A subframe handed off an app link");
    app.saveSession();
    for (auto file : {"tab-groups-cpp.json", "session-cpp.json", "browsing-history.json", "suggestion-usage.json"}) {
        std::ifstream in(std::filesystem::path(BrowserSettingsStore::appSupportDir()) / file);
        if (!in) continue;
        std::string data((std::istreambuf_iterator<char>(in)), {});
        if (data.find("return-marker") != std::string::npos) return fail("Callback persisted in browser data");
    }
    return 0;
}

} // namespace safarium
