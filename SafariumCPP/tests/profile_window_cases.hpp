#pragma once

#include "safarium_app.hpp"
#include "json_lite.hpp"
#include <algorithm>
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
        SafariumApp source(false, profile, work);
        SafariumApp personal(false, profile);
        SafariumApp hidden(true, profile);
        SafariumApp destination(false, profile, work);
        source.toolbar().newTab();
        source.navigateActiveTab("https://project.example/");
        source.transferTabForTesting(1, personal, 1);
        source.transferTabForTesting(1, hidden, 1);
        check(personal.toolbar().tabs.size() == 1 && hidden.toolbar().tabs.size() == 1 &&
              source.toolbar().tabs.size() == 2 && source.toolbar().selected == 1,
              "A live tab must stay within its profile and private browsing context");
        source.transferTabForTesting(1, destination, 1);
        check(source.toolbar().tabs.size() == 1 && destination.toolbar().tabs.size() == 2 &&
              destination.toolbar().selected == 1 && destination.toolbar().tabs.back().address == "https://project.example/",
              "A drop between windows of the same profile must still transfer the tab");
        source.navigateActiveTab("https://root.example/");
        source.openBackgroundTab("https://parent.example/");
        source.selectTab(1);
        source.openBackgroundTab("https://child.example/");
        source.toolbar().newTab();
        source.navigateActiveTab("https://unrelated.example/");
        source.transferTabForTesting(1, destination, 2);
        source.selectTab(1);
        source.closeTab(1);
        check(source.toolbar().selected == 0 && source.toolbar().tabs.front().address == "https://root.example/",
              "Moving an intermediate opener must keep its child linked to the remaining ancestor");
    }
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
    {
        SafariumApp start(false, profile, work);
        start.setViewport(1200, 800);
        start.onOpenWindow = app.onOpenWindow;
        auto menu = InputEvent::signal(InputEvent::ContextMenu);
        menu.x = 271;
        menu.y = 185;
        start.onInput(menu);
        for (int key : {KeyCode::Home, KeyCode::DownArrow, KeyCode::Return}) {
            auto ev = InputEvent::signal(InputEvent::KeyDown);
            ev.keyCode = key;
            start.onInput(ev);
        }
        check(child && child->activeProfileId() == work && child->toolbar().tabs.front().isWebPage(),
              "Opening a Start Page favorite in a new window must keep the source profile");
        child.reset();
        auto& bookmarks = profile->bookmarks;
        const auto originals = bookmarks.inFolder("Favorites");
        const auto sharedUrl = originals.front().url;
        bookmarks.addBookmark("Workspace", sharedUrl, "Study");
        bookmarks.addBookmark("Second", "https://second.example/", "Study");
        auto config = *profile->profiles.find(work);
        config.favoritesFolder = "Study";
        check(profile->profiles.updateProfile(config), "Select a profile Favorites folder");
        start.tick(1.f / 60);
        start.onInput(menu);
        for (int key : {KeyCode::End, KeyCode::Return}) {
            auto ev = InputEvent::signal(InputEvent::KeyDown);
            ev.keyCode = key;
            start.onInput(ev);
        }
        check(bookmarks.inFolder("Favorites").size() == originals.size() &&
              bookmarks.inFolder("Study").size() == 1 && bookmarks.inFolder("Study").front().title == "Second",
              "Delete must target the displayed folder even when the same URL occupies the same index in Favorites");
        auto& tab = start.toolbar().tabs.at(start.toolbar().selected);
        tab.address = "https://new.example/";
        tab.title = "Study link";
        auto add = InputEvent::signal(InputEvent::KeyDown);
        add.cmd = true;
        add.ch = 'd';
        start.onInput(add);
        check(BookmarksStore().search("Study link", "Study").size() == 1 &&
              bookmarks.search("Study link", "Favorites").empty(),
              "Add Bookmark must persist in the selected Favorites folder");
        config.favoritesFolder.clear();
        check(profile->profiles.updateProfile(config), "Restore the default Favorites folder");
    }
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
    child.reset();
    {
        bar.newTab();
        app.navigateActiveTab("https://left.example/");
        bar.newTab();
        app.navigateActiveTab("https://active.example/");
        bar.modifyTabSelection(1, false);
        std::vector<ContextMenu::Item> menu(2);
        bar.prepareTabMenu(1, menu);
        auto move = std::find_if(menu.begin(), menu.end(), [](const auto& item) {
            return item.label == "Move 2 Tabs to New Window";
        });
        if (move == menu.end() || !move->action) return false;
        app.onOpenWindow = {};
        move->action();
        Json windows;
        check(bar.tabs.size() == 3 && bar.selected == 2 && bar.multiSelection().size() == 2 &&
              Json::loadFile(BrowserSettingsStore::appSupportDir() + "/session-windows-cpp.json", windows) &&
              windows.aval.size() == 1 && windows.aval.front().get("primaryProfileId").asString() == work,
              "A rejected detach must preserve the selection and leave no blank window to restore");
        app.onOpenWindow = [&](std::shared_ptr<PlatformApp> window, WindowKind) {
            child = std::static_pointer_cast<SafariumApp>(window);
            return true;
        };
        move->action();
        check(child && child->activeProfileId() == work && child->toolbar().tabs.size() == 2 &&
              child->toolbar().tabs.front().address == "https://left.example/" &&
              child->toolbar().tabs.back().address == "https://active.example/" &&
              child->toolbar().selected == 1 && bar.tabs.size() == 1,
              "Moving multiple tabs must preserve their order and the active tab in the new window");
        app.onOpenWindow = {};
        child.reset();
    }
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
        std::weak_ptr<int> sourceArtwork;
        {
            SafariumApp source(false, profile);
            source.navigateActiveTab("https://before.example/");
            source.toolbar().newTab();
            source.navigateActiveTab("https://chosen.example/");
            source.toolbar().newTab();
            source.navigateActiveTab("https://after.example/");
            source.selectTab(1);
            auto marker = std::make_shared<int>(1);
            sourceArtwork = marker;
            source.toolbar().tabs[1].favicon = [marker](const ElementContext&, DrawList&, Rect, float) {};
            source.onWindowClosed();
        }
        check(sourceArtwork.expired() && !bar.recentlyClosed.empty() && bar.recentlyClosed.front().favicon,
              "Recently Closed artwork must belong to the receiving window after the source is destroyed");
        auto& closed = profile->recentlyClosedEntries;
        check(SafariumApp::reopenProfileClosedEntry(profile, 0, 0, &app) &&
              !closed.empty() && closed.front().tabs.size() == 2 && closed.front().selectedIdx == 0 &&
              closed.front().tabs.front().address == "https://chosen.example/",
              "Picking an earlier tab from a closed window must keep the remaining selection on its page");
        // The native window host is unavailable before platform startup.
        check(!app.reopenLastClosedTab() && !closed.empty() && closed.front().tabs.size() == 2 &&
              closed.front().tabs.front().address == "https://chosen.example/" &&
              closed.front().tabs.back().address == "https://after.example/",
              "A failed window reopen must retain the pages in Recently Closed for retry");
        app.closeTab(bar.selected);
        app.clearRecentlyClosed();
    }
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
        check(Json::loadFile(sessionPath, windows) && windows.aval.size() == 1 &&
              !windows.aval[0].has("groupId") &&
              windows.aval[0].get("tabs").aval.at(0).get("url").asString() == "https://second.example/",
              "A restart after deletion must not resurrect the other window's old group");

        const int destination = second.createTabGroup("Destination");
        check(second.switchTabGroup(destination), "Open the destination group in another window");
        second.navigateActiveTab("https://live.example/");
        const auto liveSlot = second.activeWebSlotForTesting().slotId;
        bar.newTab();
        app.navigateActiveTab("https://moved.example/");
        {
            const int stale = app.createTabGroup("Retired");
            app.createTabGroup("Unrelated");
            std::vector<ContextMenu::Item> menu(2);
            bar.prepareTabMenu(0, menu);
            auto groups = std::find_if(menu.begin(), menu.end(), [](const auto& item) {
                return item.label == "Move to Tab Group";
            });
            if (groups == menu.end()) return false;
            auto move = std::find_if(groups->children.begin(), groups->children.end(), [](const auto& item) {
                return item.label == "Retired";
            });
            if (move == groups->children.end() || !move->action || !app.tabGroupStore().removeGroup(stale))
                return false;
            move->action();
            check(bar.tabs.size() == 2 && app.tabGroupStore().groups()[stale].tabs.size() == 1 &&
                  app.tabGroupStore().groups()[stale].tabs.front().url.empty(),
                  "An old tab menu must not move a page into a replacement group");
            if (!app.tabGroupStore().removeGroup(stale)) return false;
        }
        bar.togglePin(bar.selected);
        // Make the atomic file replacement fail without affecting other
        // profile writes. Neither window may publish a failed move.
        {
            namespace fs = std::filesystem;
            const auto path = fs::path(BrowserSettingsStore::appSupportDir()) / "tab-groups-cpp.json";
            const auto backup = path.parent_path() / "before-group-change.json";
            const auto closed = bar.recentlyClosed.size();
            const auto count = app.tabGroupStore().groups().size();
            const auto sourceSlot = app.activeWebSlotForTesting().slotId;
            fs::rename(path, backup);
            fs::create_directory(path);
            check(!app.moveTabToGroup(bar.selected, destination) && bar.tabs.size() == 2 &&
                  app.activeWebSlotForTesting().slotId == sourceSlot && second.toolbar().tabs.size() == 1 &&
                  second.activeWebSlotForTesting().slotId == liveSlot,
                  "A failed group move must leave the source and live destination unchanged");
            check(!second.switchTabGroup(0) && second.activeTabGroupIndex() == destination &&
                  second.activeWebSlotForTesting().slotId == liveSlot,
                  "Switching groups after a failed save discarded the live page");
            check(app.createTabGroup("Unavailable") < 0 && app.tabGroupStore().groups().size() == count,
                  "A failed create left a temporary group in the menu");
            check(!app.deleteTabGroup(destination) && second.activeTabGroupIndex() == destination &&
                  app.tabGroupStore().groups().size() == count && bar.recentlyClosed.size() == closed,
                  "A failed deletion changed the group or Recently Closed");
            fs::remove(path);
            fs::rename(backup, path);
            if (!passed) return false;
        }
        check(app.moveTabToGroup(bar.selected, destination) && bar.tabs.size() == 1 &&
              bar.tabs.front().address == "https://first.example/" &&
              second.toolbar().tabs.size() == 2 && second.toolbar().tabs.front().pinned &&
              second.toolbar().tabs.front().address == "https://moved.example/" &&
              second.toolbar().selected == 1 && second.activeWebSlotForTesting().slotId == liveSlot,
              "Moving a pinned tab to an open group must preserve the live destination and its selection");
        check(second.switchTabGroup(0) && second.switchTabGroup(destination) &&
              second.toolbar().tabs.size() == 2 && second.toolbar().selected == 1 &&
              second.toolbar().tabs.front().address == "https://moved.example/" &&
              second.toolbar().tabs.back().address == "https://live.example/",
              "Saving an open destination must not erase the tab just moved into it");
        {
            namespace fs = std::filesystem;
            const auto backup = fs::path(sessionPath).parent_path() / "before-secondary-move.json";
            const auto source = second.activeWebSlotForTesting().slotId;
            fs::rename(sessionPath, backup);
            fs::create_directory(sessionPath);
            check(!second.moveTabToGroup(1, 0) && second.toolbar().tabs.size() == 2 &&
                  second.activeWebSlotForTesting().slotId == source &&
                  second.toolbar().tabs.back().address == "https://live.example/",
                  "A failed move to a window's own tabs must preserve its live source");
            fs::remove(sessionPath);
            fs::rename(backup, sessionPath);
        }
        second.openRecentPagesInGroupForTesting({{"New page", "https://added.example/"}}, destination);
        check(second.toolbar().tabs.size() == 3 && second.toolbar().selected == 2 &&
              second.toolbar().tabs[1].address == "https://live.example/" &&
              second.toolbar().tabs[2].address == "https://added.example/",
              "Opening a topic in the current group must preserve the selected page");
        second.openRecentPagesInGroupForTesting({{"Recent", "https://recent.example/"}}, 0);
        TabGroupStore afterRecent;
        const auto& primary = afterRecent.groups().front().tabs;
        check(second.activeTabGroupIndex() == 0 && second.toolbar().tabs.size() == 2 &&
              second.toolbar().tabs.front().address == "https://second.example/" && second.toolbar().selected == 1 &&
              second.toolbar().tabs.back().address == "https://recent.example/" &&
              primary.size() == 1 && primary.front().url == "https://first.example/",
              "Opening recent pages in a secondary window's default group must not replace the primary tabs");
        app.deleteTabGroup(destination);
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
    {
        auto fresh = std::make_shared<BrowserProfile>();
        fresh->nativeLifecycle = true;
        SafariumApp hidden(true, fresh);
        hidden.navigateActiveTab("https://private.example/");
        SafariumApp onlyNormal(false, fresh);
        onlyNormal.openInitialTabs(false);
        onlyNormal.navigateActiveTab("https://normal.example/");
        onlyNormal.tick(1.f / 60);
        TabGroupStore saved;
        const auto& tabs = saved.groups().front().tabs;
        check(tabs.size() == 1 && tabs.front().url == "https://normal.example/",
              "A new normal window must own session recovery when only private windows were open");
        // Recover even if a failed edit is undone before the next attempt.
        namespace fs = std::filesystem;
        const auto path = fs::path(BrowserSettingsStore::appSupportDir()) / "tab-groups-cpp.json";
        const auto backup = path.parent_path() / "before-checkpoint.json";
        fs::rename(path, backup);
        fs::create_directory(path);
        onlyNormal.toolbar().tabs.front().pinned = true;
        onlyNormal.tick(1.f / 60);
        onlyNormal.toolbar().tabs.front().pinned = false;
        fs::remove(path);
        std::this_thread::sleep_for(std::chrono::milliseconds(2100));
        onlyNormal.tick(1.f / 60);
        TabGroupStore retried;
        const auto& restored = retried.groups().front().tabs;
        check(fs::is_regular_file(path) && restored.size() == 1 && !restored.front().pinned &&
              restored.front().url == "https://normal.example/",
              "A failed checkpoint must be retried even when the tabs match an older snapshot");
    }
    {
        // A crash between the group and window writes leaves a stale group ID.
        const auto path = BrowserSettingsStore::appSupportDir() + "/session-windows-cpp.json";
        Json stale;
        if (!Json::parse(R"([{"groupId":"removed","tabs":[{"url":"https://deleted.example/"}],
                              "ungrouped":{"tabs":[{"url":"https://own.example/"}]}}])", stale) ||
            !Json::saveFile(path, stale)) return false;
        auto fresh = std::make_shared<BrowserProfile>();
        fresh->nativeLifecycle = true;
        SafariumApp reopened(false, fresh);
        reopened.openInitialTabs(true);
        int attempts = 0;
        std::shared_ptr<SafariumApp> restored;
        reopened.onOpenWindow = [&](std::shared_ptr<PlatformApp> window, WindowKind) {
            if (++attempts == 1) return false;
            restored = std::static_pointer_cast<SafariumApp>(window);
            return true;
        };
        reopened.tick(1.f / 60);
        reopened.tick(1.f / 60);
        Json pending;
        check(attempts == 1 && reopened.saveSession() && Json::loadFile(path, pending) &&
              pending.aval.size() == 1 && !pending.aval.front().has("groupId") &&
              pending.aval.front().get("tabs").aval.at(0).get("url").asString() == "https://own.example/",
              "Rejected windows must remain saved once with their own tabs, without retrying every frame");
        std::this_thread::sleep_for(std::chrono::milliseconds(2100));
        reopened.tick(1.f / 60);
        check(attempts == 2 && restored && restored->activeTabGroupIndex() == 0 &&
              restored->toolbar().tabs.size() == 1 && restored->toolbar().tabs.front().address == "https://own.example/" &&
              Json::loadFile(path, pending) && pending.aval.size() == 1,
              "Retry must reopen only the original ungrouped tabs, exactly once");
    }
    return passed;
}
