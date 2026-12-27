#pragma once

#include "safarium_app.hpp"
#include "json_lite.hpp"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <thread>

// Run before CEF startup. All visits and windows belong to the test profile.
inline bool exerciseProfileWindows() {
    using namespace safarium;
    using namespace lg;
    bool passed = true;
    auto check = [&](bool ok, const char* what) {
        if (!ok) { std::cerr << what << '\n'; passed = false; }
    };
    auto profile = std::make_shared<BrowserProfile>();
    profile->nativeLifecycle = true;
    SafariumApp app(false, profile);
    app.setViewport(1200, 800);
    app.openInitialTabs(true);
    auto& bar = app.toolbar();
    auto completion = [&](const std::string& query) {
        bar.focusAddress();
        auto ev = InputEvent::signal(InputEvent::KeyDown);
        ev.text = query;
        app.onInput(ev);
        auto result = bar.addressEditorText();
        ev.text.clear();
        ev.keyCode = KeyCode::Escape;
        app.onInput(ev);
        return result;
    };
    profile->history.recordVisit("https://personaldemo.example/", "Personal");
    profile->suggestionUsage.recordURLSelection("shortcut", "https://saved.example/", "Saved", false);
    profile->suggestionUsage.recordURLSelection("shortcut", "https://saved.example/", "Saved", false);
    const auto work = profile->profiles.createProfile("Work");
    {
        const std::string url = "https://shared.example/account";
        auto frame = [](int width) {
            std::vector<uint8_t> pixels(width * 160 * 4, 255);
            for (int i = 0; i < width * 160; ++i) {
                pixels[4*i] = i % 255;
                pixels[4*i+1] = pixels[4*i+2] = 0;
            }
            return Image::fromPixels(width, 160, pixels, PixelFormat::PremultipliedRGBA8);
        };
        check(profile->thumbnailCache.put(url, frame(320), true).width() == 320, "Seed Personal thumbnail");
        auto* runtime = profile->secondaryProfileRuntime(work);
        runtime->tabGroups.updateGroupTabs(0, {{"Work", url}}, 0);
        for (bool fromDisk : {false, true}) {
            if (fromDisk) profile->thumbnailCache.clearMemory();
            SafariumApp view(false, profile, work);
            view.setViewport(1200, 800);
            check(view.loadTabGroup(0) && !view.hasTabThumbnail(0),
                  "Work must not read a Personal thumbnail for the same URL");
        }
        check(runtime->thumbnailCache.put(url, frame(240), true).width() == 240, "Seed Work thumbnail");
        runtime->thumbnailCache.clearMemory();
        SafariumApp view(false, profile, work);
        view.setViewport(1200, 800);
        check(view.loadTabGroup(0) && view.activeWebSlotForTesting().thumbnail.width() == 240 &&
              profile->thumbnailCache.get(url).width() == 320, "Each profile must restore its own preview from disk");
        runtime->tabGroups.updateGroupTabs(0, {}, 0);
    }
    app.setActiveProfile(work);
    app.activeHistoryStore().recordVisit("https://workdemo.example/", "Work");
    check(app.historyStore().search("Work").size() == 1 && app.historyStore().search("Personal").empty(),
          "History must follow the window's profile");
    check(completion("personaldemo") == "personaldemo" && completion("workdemo") == "workdemo.example",
          "Address completion must use the active profile's visits");
    check(completion("shortcut") == "shortcut", "Personal learned suggestions appeared in Work");
    app.setClearHistorySheetOpen(true, true);
    auto submit = InputEvent::signal(InputEvent::KeyDown);
    submit.keyCode = KeyCode::Return;
    app.onInput(submit);
    check(!app.isClearHistorySheetOpen() && app.activeHistoryStore().entries().empty() &&
          profile->history.entries().size() == 1 && !profile->suggestionUsage.learnedURLCandidates("shortcut").empty(),
          "Clearing Work must leave Personal visits and suggestions intact");
    const auto group = app.createTabGroup("Work group");
    check(group == 1 && app.activeTabGroupStore().groups().size() == 2 && profile->tabGroups.groups().size() == 1,
          "Creating a Work tab group must not modify Personal");
    check(app.switchTabGroup(group) && app.activeTabGroupIndex() == group, "Switch to a Work tab group");
    check(app.deleteTabGroup(group) && app.activeTabGroupIndex() == 0, "Delete the active Work tab group");
    app.setActiveProfile(ProfileStore::kPersonalId);
    check(bar.recentlyClosed.empty() && app.tabGroupStore().groups().size() == 1,
          "A closed Work group must not appear in Personal");
    app.setActiveProfile(work);
    check(!bar.recentlyClosed.empty() && app.reopenLastClosedTab() &&
          app.activeTabGroupStore().groups().size() == 2 && app.activeTabGroupIndex() == 1 &&
          profile->tabGroups.groups().size() == 1, "Reopen a group in its original profile");
    app.navigateActiveTab("safarium://history");
    std::shared_ptr<SafariumApp> child;
    app.onOpenWindow = [&](std::shared_ptr<PlatformApp> window, WindowKind) {
        child = std::static_pointer_cast<SafariumApp>(window);
        return true;
    };
    auto newWindow = InputEvent::signal(InputEvent::KeyDown);
    newWindow.cmd = true;
    newWindow.ch = 'n';
    app.onInput(newWindow);
    check(child && child->activeProfileId() == work && &child->historyStore() == &app.historyStore(),
          "New Window must keep the source profile");
    child.reset();
    newWindow.shift = true;
    app.onInput(newWindow);
    check(child && child->isPrivateMode() && child->activeProfileId() == ProfileStore::kPersonalId,
          "New Private Window must not inherit Work");
    child.reset();
    bar.newTab();
    app.navigateActiveTab("https://detached.example/");
    bar.onTabDetach(1, {});
    check(child && child->activeProfileId() == work && child->toolbar().tabs.size() == 1 &&
          child->toolbar().tabs.front().address == "https://detached.example/" && bar.tabs.size() == 1,
          "Detaching a Work tab must keep its profile and address");
    app.onOpenWindow = {};
    child.reset();
    // Simulate a fresh process reading the last checkpoint before any normal
    // quit callbacks. Neither a private window nor its tabs may replace it.
    app.tick(1.f / 60);
    {
        SafariumApp hidden(true, profile);
        hidden.setViewport(1200, 800);
        hidden.navigateActiveTab("https://private.example/");
        hidden.tick(1.f / 60);
        auto fresh = std::make_shared<BrowserProfile>();
        SafariumApp recovered(false, fresh);
        recovered.openInitialTabs(true);
        check(recovered.activeProfileId() == work && recovered.toolbar().tabs.size() == 1 &&
              recovered.toolbar().tabs.front().address == "safarium://history",
              "An interrupted session must recover the active profile before normal quit");
    }
    app.saveSession();
    for (bool restore : {true, false}) {
        auto fresh = std::make_shared<BrowserProfile>();
        fresh->nativeLifecycle = true;
        SafariumApp reopened(false, fresh);
        reopened.settingsStore().data().restoreSessionOnLaunch = restore;
        reopened.setViewport(1200, 800);
        reopened.openInitialTabs(true);
        check(reopened.activeProfileId() == (restore ? work : ProfileStore::kPersonalId) &&
              reopened.toolbar().tabs.size() == 1 &&
              reopened.toolbar().tabs.front().address == (restore ? "safarium://history" : ""),
              "Only session restore should load the primary window's Work profile and group");
    }
    app.setActiveProfile(ProfileStore::kPersonalId);
    {
        // Reuse the Settings window created by Personal after switching to Work.
        std::shared_ptr<SafariumApp> settings;
        app.onOpenWindow = [&](std::shared_ptr<PlatformApp> window, WindowKind) {
            settings = std::static_pointer_cast<SafariumApp>(window);
            settings->recordedWindow.emplace();
            return true;
        };
        app.setSettingsTab(2);
        app.setSettingsSheetOpen(true);
        app.onOpenWindow = {};
        if (!settings) return false;
        app.setActiveProfile(work);
        app.setSettingsSheetOpen(true);
        check(settings->recordedWindow->activated, "Reopen the original Settings window from Work");
        auto* runtime = profile->secondaryProfileRuntime(work);
        runtime->history.recordVisit("https://workclear.example/", "Work");
        const auto personalCount = profile->history.entries().size();
        settings->setClearHistorySheetOpen(true);
        auto cancel = InputEvent::signal(InputEvent::KeyDown);
        cancel.keyCode = KeyCode::Escape;
        settings->onInput(cancel);
        check(!settings->isClearHistorySheetOpen() && runtime->history.entries().size() == 1 &&
              profile->history.entries().size() == personalCount, "Cancel must preserve both histories");
        settings->setClearHistorySheetOpen(true);
        app.setActiveProfile(ProfileStore::kPersonalId);
        settings->onInput(submit);
        check(!settings->isClearHistorySheetOpen() && runtime->history.entries().empty() && personalCount &&
              profile->history.entries().size() == personalCount, "Confirm must clear the original Work selection");
        const auto archive = profile->profiles.createProfile("Archive");
        app.setActiveProfile(archive);
        settings->setClearHistorySheetOpen(true);
        check(app.deleteProfile(archive), "Remove the profile awaiting confirmation");
        settings->onInput(submit);
        check(!settings->isClearHistorySheetOpen() && profile->history.entries().size() == personalCount &&
              !profile->profileRuntimes.contains(archive), "A stale confirmation must not clear another profile");
    }
    {
        app.navigateActiveTab("https://first.example/");
        app.saveSession();
        SafariumApp second(false, profile);
        second.setViewport(1200, 800);
        second.openInitialTabs(false);
        second.navigateActiveTab("https://second.example/");
        const int earlier = second.createTabGroup("Earlier");
        const int named = second.createTabGroup("Named");
        check(second.switchTabGroup(named), "Open a named group in the second window");
        second.navigateActiveTab("https://group.example/");
        app.saveSession();
        Json windows;
        const auto sessionPath = BrowserSettingsStore::appSupportDir() + "/session-windows-cpp.json";
        check(Json::loadFile(sessionPath, windows) && windows.aval.size() == 1 &&
              windows.aval[0].get("groupId").asString() == second.tabGroupStore().groups().at(named).id &&
              windows.aval[0].get("tabs").aval.at(0).get("url").asString() == "https://group.example/" &&
              windows.aval[0].get("ungrouped").get("tabs").aval.at(0).get("url").asString() == "https://second.example/",
              "Secondary window session preserves its group and ungrouped tabs");
        check(app.activeTabGroupIndex() == 0 && app.deleteTabGroup(earlier) &&
              second.activeTabGroupIndex() == named - 1, "Each window follows its selected group across deletion");
        check(second.switchTabGroup(0) && second.toolbar().tabs.front().address == "https://second.example/" &&
              bar.tabs.front().address == "https://first.example/", "Each window keeps its own ungrouped tabs");
        check(second.switchTabGroup(named - 1) && second.toolbar().tabs.front().address == "https://group.example/",
              "Switching back restores the secondary window's named group");
        app.saveSession();
        TabGroupStore saved;
        check(saved.activeIndex() == 0 && saved.groups()[0].tabs.at(0).url == "https://first.example/" &&
              saved.groups()[1].tabs.at(0).url == "https://group.example/",
              "Saving the primary window cannot overwrite another window's group");
        check(app.deleteTabGroup(named - 1) && second.activeTabGroupIndex() == 0 &&
              second.toolbar().tabs.front().address == "https://second.example/",
              "Deleting an open group returns the other window to its own tabs");
    }
    SafariumApp other(false, profile, work);
    other.navigateActiveTab("safarium://history");
    app.saveSession();
    Json windows;
    check(Json::loadFile(BrowserSettingsStore::appSupportDir() + "/session-windows-cpp.json", windows) &&
          windows.aval.size() == 1 && windows.aval.front().get("profileId").asString() == work,
          "Restored secondary windows need their original profile identity");
    check(app.deleteProfile(work) && other.activeProfileId() == ProfileStore::kPersonalId &&
          !std::filesystem::exists(profile->profiles.dataDirectoryFor(work)),
          "Removing Work must switch its other windows and remove saved previews");
    auto lifecycle = app.configureNativeApplication();
    SafariumApp privateWindow(true, profile);
    privateWindow.navigateActiveTab("https://private.example/");
    other.navigateActiveTab("https://second.example/");
    check(lifecycle.onQuitRequested && lifecycle.onQuitRequested(), "Quit must save before detaching windows");
    app.onWindowClosed();
    privateWindow.onWindowClosed();
    other.onWindowClosed();
    lifecycle.onWillTerminate();
    check(Json::loadFile(BrowserSettingsStore::appSupportDir() + "/session-windows-cpp.json", windows) &&
          windows.aval.size() == 1 && windows.aval[0].get("tabs").aval.size() == 1 &&
          windows.aval[0].get("tabs").aval.front().get("url").asString() == "https://second.example/" &&
          TabGroupStore().groups().front().tabs.at(0).url == "https://first.example/",
          "Quit must preserve both normal windows and exclude private tabs");
    return passed;
}
