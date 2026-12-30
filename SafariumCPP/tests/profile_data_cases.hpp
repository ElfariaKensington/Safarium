#pragma once
#include "page_tool_cases.hpp"
#include "youtube_theater.hpp"
#include <cstdlib>

inline int exerciseProfileWebsiteData(safarium::SafariumApp& app, lg::Renderer& renderer,
                                      const std::string& url,
                                      bool checkSettings = true) {
    using namespace safarium;
    using namespace lg;
    using namespace std::chrono_literals;
    namespace fs = std::filesystem;
    if (!url.starts_with("http://127.0.0.1:") || !std::getenv("SAFARIUM_PROFILE_DIR")) return 1;
    auto fail = [](const char* message) { std::cerr << "Profile data: " << message << '\n'; return 1; };
    auto until = [&](auto ready) {
#ifdef _WIN32
        const auto deadline = std::chrono::steady_clock::now() + 20s;
#else
        const auto deadline = std::chrono::steady_clock::now() + 8s;
#endif
        do {
            app.tick(.01f);
            if (ready()) return true;
#ifdef _WIN32
            pumpTestPage();
#else
            std::this_thread::sleep_for(10ms);
#endif
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    };
    auto title = [&] { return app.toolbar().tabs.at(app.toolbar().selected).title; };
    auto load = [&] {
        app.navigateActiveTab(url);
        return until([&] { return title() == "Local test" && !app.isActiveWebLoading(); });
    };
    auto mark = [&](const std::string& value) {
        app.executeActiveTabJs("document.cookie='fixture=" + value + "; path=/'; document.title=document.cookie");
        return until([&] { return title() == "fixture=" + value; });
    };
    const auto* phaseName = std::getenv("SAFARIUM_TEST_PROFILE_PHASE");
    if (!phaseName) return fail("Missing restart phase");
    const std::string_view phase(phaseName);
    const auto root = fs::path(BrowserSettingsStore::appSupportDir()) / "ProfileCPP";
    const auto personalMarker = root / "ClearSiteStorageOnLaunch";
    const auto workMarker = root / "Safarium-work" / "ClearSiteStorageOnLaunch";
    app.setViewport(1200, 800);
    app.openInitialTabs(false);
    auto& profiles = app.browserProfile()->profiles;
    const std::string work = "work";
    if (phase == "seed" && profiles.createProfile("Work") != work) return fail("Could not create Work");
    auto checkStorage = [&](const std::string& profile, const std::string& expected) {
        app.setActiveProfile(profile);
        if (!load()) return false;
        if (phase == "seed")
            app.executeActiveTabJs("localStorage.setItem('profile', '" + profile + "')");
        app.executeActiveTabJs("document.title='stored:' + localStorage.getItem('profile')");
        return until([&] { return title().starts_with("stored:"); }) && title() == "stored:" + expected;
    };
    if (phase == "reopen") {
        if (profiles.find(work) || profiles.profiles().size() != 2 || fs::exists(workMarker.parent_path()))
            return fail("Deleted Work data survived shutdown");
        const auto replacement = profiles.profiles().back().id;
        if (replacement == ProfileStore::kPersonalId || !checkStorage(replacement, "replacement") ||
            !checkStorage("personal", "personal")) return fail("Deletion affected a surviving profile");
        return 0;
    }
    if (!profiles.find(work)) return fail("Missing Work after restart");
    if (phase == "seed" || phase == "verify") {
        if (!checkStorage("personal", "personal")) return fail("Personal storage did not survive");
        if (phase == "seed") {
            // Exercise the exact script on loopback, without a network dependency.
            app.executeActiveTabJs(youtube::theaterModeScript);
            app.executeActiveTabJs(R"JS(
                cookieStore.addEventListener('change', event => {
                    if (event.changed.some(c => c.name === 'wide' && c.value === '1' && c.expires))
                        document.title = 'wide persisted';
                });
                document.cookie = 'sessionOnly=1; path=/';
                document.cookie = 'wide=1; path=/';
            )JS");
            if (!until([&] { return title() == "wide persisted"; })) return fail("Theater mode did not persist");
        }
        if (!checkStorage(work, phase == "seed" ? work : "null")) return fail("Unexpected Work storage");
        if (fs::exists(personalMarker) || fs::exists(workMarker)) return fail("Cleanup marker left behind");
        if (phase == "verify") {
            app.executeActiveTabJs("localStorage.setItem('profile','deleted')");
            if (!mark("Deleted") || !app.deleteProfile(work) || app.activeProfileId() != "personal")
                return fail("Could not delete the active profile");
            const auto replacement = profiles.createProfile("Work");
            if (replacement.empty() || !checkStorage(replacement, "null"))
                return fail("A new profile inherited deleted local storage");
            app.executeActiveTabJs("document.title='cookies:' + document.cookie");
            if (!until([&] { return title().starts_with("cookies:"); }) || title() != "cookies:")
                return fail("A new profile inherited deleted cookies");
            app.executeActiveTabJs("localStorage.setItem('profile','replacement'); document.title='saved'");
            if (!until([&] { return title() == "saved"; })) return fail("Could not save replacement storage");
        }
        return 0;
    }
    if (phase != "clear" || !checkStorage(work, work)) return fail("Work storage did not survive restart");
    app.setActiveProfile(ProfileStore::kPersonalId);
    if (!load()) return fail("Could not load Personal");
    app.executeActiveTabJs("document.title='restart:' + document.cookie");
    if (!until([&] { return title().starts_with("restart:"); }) || title() != "restart:wide=1")
        return fail("Restart should only restore the theater preference");
    app.executeActiveTabJs("document.cookie='wide=; path=/; max-age=0'");
    if (!mark("Personal")) return fail("Could not seed Personal");
    app.setActiveProfile(work);
    if (!load()) return fail("Could not load Work");
    app.executeActiveTabJs("document.title=document.cookie || 'empty'");
    if (!until([&] { return title() == "empty"; })) return fail("Work inherited Personal cookies");
    if (!mark("Work")) return fail("Could not seed Work");
    if (checkSettings) {
        auto label = [&](const std::string& text, bool click = false) {
            DrawList frame;
            app.buildDrawList(frame, renderer);
            // The sheet paints after the toolbar and Settings, which repeat the host and Done.
            for (auto it = frame.texts.rbegin(); it != frame.texts.rend(); ++it) {
                const auto& item = *it;
                if (item.text != text) continue;
                if (click) {
                    auto e = InputEvent::signal(InputEvent::MouseDown);
                    e.x = item.x;
                    e.y = item.y;
                    app.onInput(e);
                    e.type = InputEvent::MouseUp;
                    app.onInput(e);
                }
                return true;
            }
            return false;
        };
        app.setSettingsTab(2);
        app.setSettingsSheetOpen(true, true);
        if (!until([&] { return label("Manage Website Data…", true); }))
            return fail("Could not open Manage Website Data");
        if (!until([&] { return label("1 cookie"); }) || !label("127.0.0.1", true))
            return fail("Settings did not list the Work cookie");
        if (!label("Remove", true) ||
            !until([&] { return label("No stored website data"); }))
            return fail("Could not remove the loopback domain through Settings");
        if (!label("Done", true) || !until([&] { return !label("No stored website data"); }))
            return fail("Could not close Manage Website Data");
        app.setSettingsSheetOpen(false, true);
        app.executeActiveTabJs("document.title=document.cookie || 'removed'");
        if (!until([&] { return title() == "removed"; })) return fail("Settings left Work cookies behind");
        if (!mark("Work")) return fail("Could not reseed Work");
    }
    app.setClearHistorySheetOpen(true, true);
    auto submit = InputEvent::signal(InputEvent::KeyDown);
    submit.keyCode = KeyCode::Return;
    app.onInput(submit);
    if (!until([&] { return fs::exists(personalMarker) || fs::exists(workMarker); }))
        return fail("No cleanup scheduled after clearing Work");
    app.executeActiveTabJs("document.title='after:' + document.cookie");
    if (!until([&] { return title().starts_with("after:"); })) return fail("Could not inspect Work");
    const bool cleared = title() == "after:" && !fs::exists(personalMarker) && fs::exists(workMarker);
    app.setActiveProfile(ProfileStore::kPersonalId);
    if (!until([&] { return !app.isActiveWebLoading() && app.hasActiveWebFrame(); }))
        return fail("Personal did not restore");
    app.executeActiveTabJs("document.title='after:' + document.cookie");
    if (!until([&] { return title().starts_with("after:"); })) return fail("Could not inspect Personal");
    if (!cleared || title() != "after:fixture=Personal") return fail("Wrong profile cleared");
    return 0;
}
