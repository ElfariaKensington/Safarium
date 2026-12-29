#include "safarium_app.hpp"
#include "download_dock.hpp"
#ifdef __APPLE__
#include "extension_runtime_mac.hpp"
#endif
#include <algorithm>
#include <set>

namespace safarium {
using namespace lg;

void SafariumApp::refreshMenuAppearance() {
    MenuBarStyleConfig style;
    style.preferGlobalMenuOnLinux = true;
    // Resize the offscreen browser once for each reveal.
    style.barRevealDuration = 0;
    if (darkMode_) {
        // The in-window menu bar composites a second fill above the glass.
        style.dropdownBackground = Vec4::hex(0x303035, .55f);
        style.dropdownBorder = Vec4::hex(0, .38f);
        style.dropdownTextColor = Vec4::hex(0xffffff, .85f);
        style.dropdownDisabledTextColor = Vec4::hex(0xffffff, .24f);
        style.dropdownShortcutColor = Vec4::hex(0xffffff, .55f);
        style.dropdownSeparatorColor = Vec4::hex(0xffffff, .16f);
        style.dropdownCornerRadius = 13.f;
        style.dropdownRowHeight = 24.f;
        style.separatorHeight = 11.f;
        style.dropdownMinWidth = 178.f;
    }
    setMenuBarStyle(style);
}

void SafariumApp::registerBrowserWindow() {
    if (!profile_->nativeLifecycle) return;
    auto& windows = profile_->browserWindows;
    if (std::find(windows.begin(), windows.end(), this) == windows.end()) windows.push_back(this);
    if (!profile_->activeBrowserWindow) profile_->activeBrowserWindow = this;
    if (windows.size() > 1 && !privateMode_ && auxiliaryWindow_ == AuxiliaryWindow::None && !profile_->terminating) {
        for (auto* w : windows) {
            if (w && w->primaryWindow_) { w->saveSecondaryWindowsSession(); break; }
        }
    }
}

void SafariumApp::unregisterBrowserWindow() {
    auto& windows = profile_->browserWindows;
    const bool removed = std::erase(windows, this) != 0;
    if (removed && !profile_->terminating) {
        for (auto* peer : windows) {
            if (!sharesDownloadsWith(*peer)) continue;
            bool changed = false;
            for (auto& entry : peer->bar_.downloads.entries) {
                if (entry.sourceWindow != windowIdentity_) continue;
                entry.cancel = {};
                entry.setPaused = {};
                entry.onResumeAttempt = {};
                entry.retry = {};
                if (!entry.canceled && entry.progress < 1.f) {
                    entry.paused = false;
                    entry.canceled = true;
                    entry.detail = "Stopped";
                    changed = true;
                }
            }
            if (changed) peer->wakeDisplay();
        }
    }
    if (profile_->activeBrowserWindow == this)
        profile_->activeBrowserWindow = windows.empty() ? nullptr : windows.back();
    if (profile_->activeKeyWindow == this)
        profile_->activeKeyWindow = profile_->activeBrowserWindow;
    // Registration happens before the host accepts a new browser window.
    // A rejected or auxiliary window can disappear without onWindowClosed.
    if (removed && !primaryWindow_ && !privateMode_ && !profile_->terminating) {
        for (auto* w : windows) {
            if (w && w->primaryWindow_) { w->saveSecondaryWindowsSession(); break; }
        }
    }
}

void SafariumApp::onWindowClosed() {
#ifdef __APPLE__
    windowPlacement_.reset();
#endif
    recordWindowClosedEntries();
    const bool wasPrimary = primaryWindow_;
    if (!privateMode_ && auxiliaryWindow_ == AuxiliaryWindow::None && !profile_->terminating) {
        if (wasPrimary) saveSession();
        else if (activeTabGroupIndex() != 0) saveCurrentTabGroup();
    }
    if (auxiliaryWindow_ == AuxiliaryWindow::None) {
        transferWindowDownloads();
        if (profile_->browserWindows.size() <= 1) {
            unpublishAllDownloadDockProgress();
        } else {
            for (const auto& [id, track] : cefDownloadTracks_)
                if (track.sourceSlot) finishDownloadDockProgress(id, "", false);
        }
    }
    unregisterBrowserWindow();
    if (wasPrimary) {
        for (auto* w : profile_->browserWindows) {
            if (w && !w->privateMode_ && w->auxiliaryWindow_ == AuxiliaryWindow::None) {
                w->primaryWindow_ = true;
                if (!profile_->terminating) {
#ifdef __APPLE__
                    w->savePrimaryFrame();
#endif
                    w->saveSession();
                }
                break;
            }
        }
    }
    if (profile_->nativeLifecycle) closeWebTabs(false);
    tabWindowHandle_ = 0;
    if (privateMode_) {
        const auto& windows = profile_->browserWindows;
        const bool anyPrivateRemaining = std::any_of(windows.begin(), windows.end(), [](const SafariumApp* w) {
            return w && w->privateMode_;
        });
        if (!anyPrivateRemaining) WebEngine::shared().resetPrivateSession();
    }
}

void SafariumApp::openExternalURLs(const std::vector<std::string>& urls) {
    if (urls.empty()) return;
    auto usable = [](const SafariumApp* w) {
        return w && !w->privateMode_ && w->auxiliaryWindow_ == AuxiliaryWindow::None;
    };
    auto* target = profile_->activeBrowserWindow;
    if (!usable(target)) {
        const auto& windows = profile_->browserWindows;
        auto it = std::find_if(windows.begin(), windows.end(), usable);
        target = it == windows.end() ? nullptr : *it;
    }
    if (!target) {
        auto child = std::make_shared<SafariumApp>(false, profile_);
        child->primaryWindow_ = true;
        if (!openApplicationWindow(child)) return;
        target = child.get();
    }
    if (target->welcome_) target->finishWelcome(false, true);
    if (target->tabOverviewOpen_ || target->overviewAnimating_) target->setTabOverviewOpen(false, true);
    for (const auto& url : urls) {
        if (target->bar_.tabs.empty() || target->activeTabIsStartPage()) {
            if (target->bar_.tabs.empty()) target->bar_.newTab();
            target->navigateActiveTab(url);
        } else {
            target->syncWebTabsSize();
            target->openLinkInTab(target->webTabs_[target->bar_.selected].slotId, url, true, false);
        }
    }
    target->activateWindow();
    target->wakeDisplay();
}

AppLifecycleConfig SafariumApp::configureNativeApplication() {
    profile_->nativeLifecycle = true;
    registerBrowserWindow();
    auto profile = profile_;
    profile->notifications.enableNativeNotifications();
    std::weak_ptr<BrowserProfile> weakProfile = profile;
    profile->notifications.findOpenClock = [weakProfile](const std::string& url, std::string& actual) -> WebTab* {
        auto profile = weakProfile.lock();
        if (!profile) return nullptr;
        auto selected = [&](SafariumApp* window) -> WebTab* {
            if (!window || window->privateMode_ || window->auxiliaryWindow_ != AuxiliaryWindow::None) return nullptr;
            const int i = window->bar_.selected;
            if (i < 0 || i >= int(window->webTabs_.size())) return nullptr;
            const auto& slot = window->webTabs_[i];
            if (!slot.tab || slot.isLoading || !sameNotifyPage(slot.url, url)) return nullptr;
            actual = slot.url;
            return slot.tab.get();
        };
        if (auto* tab = selected(profile->activeBrowserWindow)) return tab;
        for (auto* window : profile->browserWindows)
            if (auto* tab = selected(window)) return tab;
        return nullptr;
    };
    profile->aiGate->setOnRequest([weakProfile]() {
        if (auto p = weakProfile.lock()) {
            for (auto* w : p->browserWindows) {
                if (w) w->wakeDisplay();
            }
        }
    });
    profile->aiGate->start();
    applyAppAppearance();

    AppLifecycleConfig lifecycle;
    lifecycle.keepAliveWithoutWindows = true;
#ifdef __APPLE__
    lifecycle.backgroundTickIntervalSeconds = 1.0f;
    lifecycle.onBackgroundTick = [profile](float) {
#else
    lifecycle.backgroundTickIntervalSeconds = .05f;
    lifecycle.onBackgroundTick = [profile, ranInBackground = false](float) mutable {
#endif
        if (liveWindowCount() == 0) {
            profile->aiGate->tick({},{});
#ifndef __APPLE__
            // Platforms without a Dock reopen action need a real notification
            // activation route if the app is to remain alive with no windows.
            const auto& tasks = profile->notifications.store.tasks();
            bool active = std::any_of(tasks.begin(), tasks.end(), [](const auto& task) { return task.active; });
            ranInBackground |= active;
            // A just-posted one-off notification must remain clickable even
            // after its task is removed from the store.
            if (!ranInBackground || !profile->notifications.deliveryAvailable() ||
                !queryNotificationCapabilities().supportsActivationCallbacks) {
                requestApplicationQuit();
                return;
            }
#endif
            WebEngine::shared().pumpMessageLoop();
        }
#ifndef __APPLE__
        else ranInBackground = false;
#endif
        profile->notifications.tick(notificationTime());
        if (profile->notifications.isBusy()) {
            WebEngine::shared().pumpMessageLoop();
            for (auto* w : profile->browserWindows) {
                if (w) { w->wakeDisplay(); break; }
            }
        }
    };
    lifecycle.onReopen = [profile](bool visible) {
        if (auto* window = profile->activeBrowserWindow) {
            window->activateWindow();
            return;
        }
        if (visible) return;
        auto child = std::make_shared<SafariumApp>(false, profile);
        child->beginWelcome(false);
        child->openInitialTabs(false);
        openApplicationWindow(child);
    };
    // Windows and Linux detach windows before onWillTerminate. Save once
    // while the complete set is still available, before close callbacks run.
    auto saveForQuit = [profile] {
        if (profile->terminating) return;
        SafariumApp* sessionOwner = nullptr;
        for (auto* w : profile->browserWindows) {
            if (w && !w->privateMode_ && w->primaryWindow_) { sessionOwner = w; break; }
        }
        if (!sessionOwner) {
            for (auto* w : profile->browserWindows) {
                if (w && !w->privateMode_ && w->auxiliaryWindow_ == AuxiliaryWindow::None) { sessionOwner = w; break; }
            }
        }
        if (sessionOwner) sessionOwner->saveSession();
        profile->terminating = true;
    };
    lifecycle.onQuitRequested = [saveForQuit] {
        saveForQuit();
        return true;
    };
    lifecycle.onWillTerminate = [profile, saveForQuit] {
        saveForQuit();
        profile->aiGate->stop();
        profile->notifications.stop();
    };
    std::weak_ptr<BrowserProfile> weak = profile;
    setNotificationActivationCallback([weak](DesktopNotificationActivation) {
        if (auto profile = weak.lock()) {
            if (auto* window = profile->activeBrowserWindow) window->activateWindow();
            else triggerApplicationReopen();
        }
    });
    return lifecycle;
}

void SafariumApp::openBookmarkFileDialog(bool importing) {
    if (isFileDialogOpen()) return;
    bookmarkFile_ = importing ? BookmarkFile::Import : BookmarkFile::Export;
    bookmarkFileError_.clear();
    fileDialogSlotId_ = 0;
    fileDialogReq_ = {importing ? "Import Browsing Data" : "Export Safarium Bookmarks", "", false};
    fileDialogEdit_.setText("");
    fileDialogInputFocused_ = true;
    FileDialogOptions options;
    options.title = fileDialogReq_.title;
    options.filters = {{"HTML", {"html"}}};
    if (importing) { options.mode = FileDialogMode::OpenFilesAndFolders; options.acceptLabel = "Import"; }
    else {
        options.mode = FileDialogMode::SaveFile;
        options.suggestedName = "Safarium Bookmarks.html";
    }
    openNativeFileDialog(std::move(options));
}

void SafariumApp::openBrowserProfileImport(const std::string& browser) {
    if (isFileDialogOpen()) return;
    bookmarkFile_ = BookmarkFile::Import;
    bookmarkFileError_.clear();
    fileDialogSlotId_ = 0;
    fileDialogReq_ = {"Import Browsing Data", "", false};
    fileDialogEdit_.setText("");
    fileDialogSheet_.open();
    refreshImportProfiles(browser);
}

void SafariumApp::refreshImportProfiles(std::string browser, std::filesystem::path previous) {
    importProfilePopup_.close();
    importProfilePopup_.onChange = {};
    selectedBrowserProfiles_.clear();
    importProfilePopup_.contextMenu.items.clear();
    for (const auto& profile : discoverImportProfiles()) {
        if (profile.browser != browser) continue;
        selectedBrowserProfiles_.push_back(profile);
        importProfilePopup_.addItem(profile.name, int(selectedBrowserProfiles_.size()));
    }
    if (selectedBrowserProfiles_.empty()) {
        answerFileDialog({});
        return;
    }
    int selected = 1;
    for (size_t i = 0; i < selectedBrowserProfiles_.size(); ++i)
        if (selectedBrowserProfiles_[i].directory == previous) selected = int(i + 1);
    configureSettingsPopup(importProfilePopup_);
    importProfilePopup_.setValue(selected);
    importProfilePopup_.onChange = [this](int id) {
        if (id > 0 && id <= int(selectedBrowserProfiles_.size()))
            beginProfileImport(selectedBrowserProfiles_[id - 1].directory);
    };
    beginProfileImport(selectedBrowserProfiles_[selected - 1].directory);
}

#ifdef __APPLE__
void applyMacAppAppearance(const std::string& name, bool stockIcon);
#endif

void SafariumApp::applyAppAppearance() {
    const auto& prefs = settingsStore_.data();
    const auto name = prefs.effectiveAppName();
    if (!profile_->nativeLifecycle) return;
#ifdef __APPLE__
    applyMacAppAppearance(name, prefs.useStockSafariAppIcon);
#endif
    for (auto* window : profile_->browserWindows) {
        window->syncWindowTitle();
    }
    installApplicationMenu();
}

void SafariumApp::installApplicationMenu() {
    const auto name = settingsStore_.data().effectiveAppName();
    std::weak_ptr<BrowserProfile> weak = profile_;
    auto active = [weak]() -> SafariumApp* {
        auto profile = weak.lock();
        auto* browser = profile ? profile->activeBrowserWindow : nullptr;
        return browser && !browser->privateLocked_ && !browser->welcome_ ? browser : nullptr;
    };
    // Settings and New Window also work without an active browser. Keep
    // their fallback windows from opening behind the first-run sheet.
    auto inSetup = [weak] {
        auto profile = weak.lock();
        return profile && profile->activeBrowserWindow && profile->activeBrowserWindow->welcome_;
    };
    using Action = std::function<void(SafariumApp&)>;
    auto item = [active](std::string title, Action action, MenuBarShortcut shortcut = {}, std::string symbol = {}) {
        AppMenuItem result;
        result.title = std::move(title);
        result.shortcut = std::move(shortcut);
        result.symbol = std::move(symbol);
        result.onAction = [active, action] { if (auto* app = active()) action(*app); };
        result.onValidate = [active](AppMenuItemState& state) { state.enabled = active() != nullptr; };
        return result;
    };
    auto role = [](std::string title, MenuBarRole role, MenuBarShortcut shortcut = {}) {
        AppMenuItem result;
        result.title = std::move(title);
        result.role = role;
        result.shortcut = std::move(shortcut);
        return result;
    };
    auto submenu = [](std::string title, std::vector<AppMenuItem> children) {
        AppMenuItem result;
        result.title = std::move(title);
        result.submenu = std::move(children);
        return result;
    };
    auto key = [](std::string value, bool shift = false, bool alt = false, bool ctrl = false) {
        return MenuBarShortcut::primaryKey(std::move(value), shift, alt, ctrl);
    };
    auto separator = AppMenuItem::makeSeparator();
    auto settings = [weak, active, inSetup](std::string title, int pane, MenuBarShortcut shortcut = {}, std::string symbol = {}) {
        AppMenuItem menuItem;
        menuItem.title = std::move(title);
        menuItem.shortcut = std::move(shortcut);
        menuItem.symbol = std::move(symbol);
        menuItem.onValidate = [inSetup](AppMenuItemState& state) { state.enabled = !inSetup(); };
        menuItem.onAction = [weak, active, inSetup, pane] {
            if (inSetup()) return;
            if (auto profile = weak.lock()) {
                if (auto* browser = active()) {
                    browser->setSettingsTab(pane);
                    browser->setSettingsSheetOpen(true);
                } else if (auto existing = profile->settingsWindow.lock()) {
                    existing->setSettingsTab(pane);
                    existing->activateWindow();
                } else {
                    auto child = std::make_shared<SafariumApp>(false, profile);
                    child->setSettingsTab(pane);
                    child->configureAuxiliaryWindow(AuxiliaryWindow::Settings);
                    child->setSettingsSheetOpen(true, true);
                    if (openApplicationWindow(child)) profile->settingsWindow = child;
                }
            }
        };
        return menuItem;
    };
    auto windowItem = [weak, key, active, inSetup](bool privateMode) {
        AppMenuItem result;
        result.title = privateMode ? "New Private Window" : "New Window";
        result.shortcut = key("n", privateMode);
        result.onValidate = [inSetup](AppMenuItemState& state) { state.enabled = !inSetup(); };
        result.onAction = [weak, active, inSetup, privateMode] {
            if (inSetup()) return;
            if (auto profile = weak.lock()) {
                std::string sourcePage;
                auto* source = active();
                if (source && source->privateMode_ == privateMode &&
                    source->bar_.selected >= 0 && source->bar_.selected < int(source->bar_.tabs.size()))
                    sourcePage = source->bar_.tabs[source->bar_.selected].address;
                auto child = std::make_shared<SafariumApp>(privateMode, profile,
                    source ? source->activeProfileId_ : ProfileStore::kPersonalId);
                child->openInitialTabs(false, std::move(sourcePage));
                openApplicationWindow(child);
            }
        };
        return result;
    };
    AppMenuItem reopen;
    reopen.title = "Reopen Last Closed Tab";
    reopen.shortcut = key("t", true);
    reopen.onAction = [weak, active] {
        if (auto profile = weak.lock()) {
            SafariumApp::reopenProfileClosedEntry(profile, 0, -1, active());
        }
    };
    reopen.onValidate = [weak, active](AppMenuItemState& state) {
        auto profile = weak.lock();
        auto* app = active();
        const bool blockedByPrivate = (app && app->privateMode_);
        const auto* entries = app ? &app->activeClosedEntries() : profile ? &profile->recentlyClosedEntries : nullptr;
        const bool hasEntries = entries && !entries->empty() && !blockedByPrivate;
        state.enabled = hasEntries;
        if (hasEntries) {
            switch (entries->front().kind) {
                case RecentlyClosedEntry::Kind::Window:   state.title = "Reopen Last Closed Window"; break;
                case RecentlyClosedEntry::Kind::TabGroup: state.title = "Reopen Last Closed Tab Group"; break;
                case RecentlyClosedEntry::Kind::Tab:      state.title = "Reopen Last Closed Tab"; break;
            }
        } else {
            state.title = "Reopen Last Closed Tab";
        }
    };
    auto website = item("Settings for This Website…", [](SafariumApp& app) { app.setWebsiteSettingsOpen(true); });
    website.onValidate = [active](AppMenuItemState& state) {
        auto* app = active();
        auto host = app && app->bar_.selected >= 0 && app->bar_.selected < int(app->bar_.tabs.size())
            ? BrowserSettingsStore::extractHost(app->bar_.tabs[app->bar_.selected].address) : std::string{};
        state.enabled = !host.empty();
        state.title = host.empty() ? "Settings for This Website…" : "Settings for " + host + "…";
    };
    auto quit = role("Quit " + name, MenuBarRole::QuitApp, key("q"));
    quit.onAction = [] { requestApplicationQuit(); };
    AppMenuBar menu;
    menu.menus.push_back({"app", name, MenuBarRole::AppMenu, {
        role("About " + name, MenuBarRole::About),
        settings(name + " Extensions…", 4), separator,
        settings("Settings…", 0, key(","), "gearshape"),
        item("Privacy Report…", [](SafariumApp& app) { app.setPrivacySheetOpen(true); }, {}, "shield.lefthalf.filled"),
        settings("Privacy Settings…", 2, {}, "shield.lefthalf.filled"), separator,
        website, item("Clear History…", [](SafariumApp& app) { app.setClearHistorySheetOpen(true); }), separator,
#ifdef __APPLE__
        role("Services", MenuBarRole::ServicesSubmenu), separator,
        role("Hide " + name, MenuBarRole::HideApp, key("h")),
        role("Hide Others", MenuBarRole::HideOthers, key("h", false, true)),
        role("Show All", MenuBarRole::ShowAll), separator,
#endif
        quit
    }});
    AppMenuItem browserImport;
    browserImport.title = "Import from Browser";
    browserImport.onWillOpen = [item, inSetup](auto& children) {
        children.clear();
        if (inSetup()) return;
        std::set<std::string> browsers;
        for (const auto& profile : discoverImportProfiles()) {
            if (!browsers.insert(profile.browser).second) continue;
            children.push_back(item(profile.browser + "…", [browser = profile.browser](SafariumApp& app) {
                app.openBrowserProfileImport(browser);
            }));
        }
        if (children.empty()) {
            AppMenuItem empty;
            empty.title = "No browsers found";
            empty.enabled = false;
            children.push_back(std::move(empty));
        }
    };
    auto activeKey = [weak, active]() -> SafariumApp* {
        auto profile = weak.lock();
        if (profile && profile->activeKeyWindow && !profile->activeKeyWindow->privateLocked_)
            return profile->activeKeyWindow;
        return active();
    };
    AppMenuItem closeTab;
    closeTab.title = "Close Tab";
    closeTab.shortcut = key("w");
    closeTab.onAction = [activeKey] {
        if (auto* app = activeKey()) {
            if (app->closeFocusedDevTools()) return;
            if (app->welcome_ || app->auxiliaryWindow_ != AuxiliaryWindow::None) app->closeWindow();
            else app->closeTab(app->bar_.selected);
        }
    };
    closeTab.onValidate = [activeKey](AppMenuItemState& state) {
        state.enabled = activeKey() != nullptr;
    };
    AppMenuItem closeWindow = role("Close Window", MenuBarRole::CloseWindow, key("w", true));
    closeWindow.onAction = [activeKey] {
        if (auto* app = activeKey()) {
            if (app->closeFocusedDevTools()) return;
            app->closeWindow();
        }
    };
    closeWindow.onValidate = [activeKey](AppMenuItemState& state) {
        state.enabled = activeKey() != nullptr;
    };
    AppMenuItem profilesSubmenu;
    profilesSubmenu.title = "New Window With Profile";
    profilesSubmenu.onWillOpen = [weak, settings, inSetup](std::vector<AppMenuItem>& items) {
        items.clear();
        if (inSetup()) return;
        auto profile = weak.lock();
        if (profile && profile->profiles.isEnabled()) {
            for (const auto& p : profile->profiles.profiles()) {
                AppMenuItem item;
                item.title = p.name;
                const std::string pid = p.id;
                item.onAction = [weak, pid] {
                    if (auto prof = weak.lock()) {
                        auto child = std::make_shared<SafariumApp>(false, prof, pid);
                        child->openInitialTabs(false);
                        openApplicationWindow(child);
                    }
                };
                items.push_back(std::move(item));
            }
            AppMenuItem sep;
            sep.separator = true;
            items.push_back(std::move(sep));
        }
        AppMenuItem manage = settings("Manage Profiles…", 11);
        items.push_back(std::move(manage));
    };
    menu.menus.push_back({"file", "File", MenuBarRole::None, {
        windowItem(false), windowItem(true), profilesSubmenu,
        item("New Tab", [](SafariumApp& app) { app.bar_.newTab(); }, key("t")), reopen,
        item("Open Location…", [](SafariumApp& app) { app.bar_.focusAddress(); }, key("l")), separator,
        closeTab,
        closeWindow,
        item("Close All Windows", [weak](SafariumApp&) {
            if (auto profile = weak.lock()) {
                auto windows = profile->browserWindows;
                for (auto* window : windows) window->closeWindow();
                if (auto w = profile->settingsWindow.lock()) w->closeWindow();
                if (auto w = profile->privacyReportWindow.lock()) w->closeWindow();
            }
        }, key("w", true, true)), separator,
        [&]() {
            AppMenuItem shareItem = item("Share…", [](SafariumApp& app) { app.openShareMenu(); }, {}, "square.and.arrow.up");
            shareItem.onValidate = [activeKey](AppMenuItemState& state) {
                auto* app = activeKey();
                state.enabled = app != nullptr && !app->isTabOverviewOpen() && app->toolbar().canShare;
            };
            return shareItem;
        }(),
        item("Export as PDF…", [](SafariumApp& app) { app.saveActivePageAsPdf(); }), separator,
        item("Import Browsing Data from File or Folder…", [](SafariumApp& app) { app.openBookmarkFileDialog(true); }),
        item("Export Bookmarks to HTML…", [](SafariumApp& app) { app.openBookmarkFileDialog(false); }),
        browserImport, separator,
        item("Print…", [](SafariumApp& app) { app.printActivePage(); }, key("p"), "printer")
    }});
    auto edit = [activeKey, key](std::string title, char ch, bool shift = false) {
        AppMenuItem result;
        result.title = std::move(title);
        result.shortcut = key(std::string(1, ch), shift);
        result.onAction = [activeKey, ch, shift] {
            if (auto* app = activeKey()) {
                InputEvent ev{};
                ev.type = InputEvent::KeyDown;
                ev.ch = ch;
                ev.shift = shift;
#ifdef __APPLE__
                ev.cmd = true;
#else
                ev.ctrl = true;
#endif
                app->onInput(ev);
            }
        };
        result.onValidate = [activeKey](AppMenuItemState& state) { state.enabled = activeKey() != nullptr; };
        return result;
    };
    menu.menus.push_back({"edit", "Edit", MenuBarRole::None, {
        edit("Undo", 'z'), edit("Redo", 'z', true), separator,
        edit("Cut", 'x'), edit("Copy", 'c'),
        item("Copy Page Address", [](SafariumApp& app) { app.copyActiveUrl(); }, key("c", true)),
        edit("Paste", 'v'), edit("Select All", 'a'), separator,
        submenu("Find", {
            item("Find…", [](SafariumApp& app) { app.setFindBarOpen(true); }, key("f")),
            item("Find Next", [](SafariumApp& app) { app.findNext(true); }, key("g")),
            item("Find Previous", [](SafariumApp& app) { app.findNext(false); }, key("g", true)),
            separator, item("Search Web…", [](SafariumApp& app) { app.bar_.focusAddress(); }, key("f", false, true))
        }), separator, settings("AutoFill Settings…", 8)
    }});
    std::vector<AppMenuItem> layouts;
    for (const auto& [id, title] : {std::pair{"compact", "Compact"}, {"separate", "Separate"}, {"vertical", "Vertical"}}) {
        auto layout = item(title, [id](SafariumApp& app) {
            app.settingsStore_.data().tabLayout = id;
            app.settingsStore_.save();
            app.layoutAlternateTabs();
        });
        layout.onValidate = [active, id](AppMenuItemState& state) {
            auto* app = active();
            state.enabled = app != nullptr;
            state.checked = app && app->settingsStore_.data().tabLayout == id;
        };
        layouts.push_back(std::move(layout));
    }
    auto sidebar = item("Show Sidebar", [activeKey](SafariumApp& app) {
#ifdef __APPLE__
        // AppKit tries this menu equivalent before delivering keyDown to the
        // window. Route just the key through normal input, never a menu click.
        if (extensions::sidebarKeyEquivalent()) {
            auto key = InputEvent::signal(InputEvent::KeyDown);
            key.ch = 'l';
            key.cmd = key.shift = true;
            if (auto* target = activeKey()) target->onInput(key);
            return;
        }
#endif
        if (!app.tabOverviewOpen_) app.setSidebarOpen(!app.sidebarOpen_);
    }, key("l", true));
    sidebar.onValidate = [active](AppMenuItemState& state) {
        auto* app = active();
        state.enabled = app != nullptr && !app->tabOverviewOpen_;
        state.title = app && app->sidebarOpen_ ? "Hide Sidebar" : "Show Sidebar";
    };
    auto favorites = item("Show Favorites Bar", [](SafariumApp& app) {
        auto& setting = app.settingsStore_.data().showFavoritesBar;
        setting = !setting;
        app.settingsStore_.save();
        app.layoutAlternateTabs();
    }, key("b", true));
    favorites.onValidate = [active](AppMenuItemState& state) {
        auto* app = active();
        state.enabled = app != nullptr;
        state.title = app && app->settingsStore_.data().showFavoritesBar ? "Hide Favorites Bar" : "Show Favorites Bar";
    };
    auto overview = item("Show Tab Overview", [](SafariumApp& app) { app.setTabOverviewOpen(!app.tabOverviewOpen_); }, key("\\", true), "square.grid.2x2");
    overview.onValidate = [active](AppMenuItemState& state) {
        auto* app = active();
        state.enabled = app != nullptr;
        state.title = app && app->tabOverviewOpen_ ? "Hide Tab Overview" : "Show Tab Overview";
    };
    auto bookmarksSidebar = [](SafariumApp& app) { if (!app.tabOverviewOpen_) { app.setSidebarMode(SidebarMode::Bookmarks); app.setSidebarOpen(true); } };
    auto readingSidebar = [](SafariumApp& app) { if (!app.tabOverviewOpen_) { app.setSidebarMode(SidebarMode::ReadingList); app.setSidebarOpen(true); } };
#ifdef __APPLE__
    auto fullscreen = item("Enter Full Screen", [](SafariumApp& app) {
        if (app.fullscreenHost_ && app.fullscreenHost_->isFullscreenActive()) {
            const int index = app.findTabIndexBySlotId(app.fullscreenHost_->fullscreenTabSlotId());
            if (index >= 0) app.fullscreenHost_->requestUserExit(app.webTabs_[index].tab.get());
        } else {
            app.setWindowFullscreen(!app.isWindowFullscreen());
        }
    }, key("f", false, false, true));
    fullscreen.onValidate = [active](AppMenuItemState& state) {
        auto* app = active();
        state.enabled = app != nullptr;
        if (!app) return;
        state.title = (app->isWindowFullscreen() ||
            (app->fullscreenHost_ && app->fullscreenHost_->isFullscreenActive()))
            ? "Exit Full Screen" : "Enter Full Screen";
    };
#else
    auto fullscreen = role("Enter Full Screen", MenuBarRole::ToggleFullScreen, key("f", false, false, true));
#endif
    auto reader = item("Show Reader", [](SafariumApp& app) { app.toggleReaderMode(); }, key("r", true));
    reader.onValidate = [active](AppMenuItemState& state) {
        auto* app = active();
        const bool activeReader = app != nullptr && app->isReaderModeActive();
        state.enabled = app != nullptr && (activeReader || app->isReaderModeAvailable());
        state.title = activeReader ? "Hide Reader" : "Show Reader";
    };
    menu.menus.push_back({"view", "View", MenuBarRole::None, {
        item("Customize Toolbar…", [](SafariumApp& app) { app.bar_.onAction(BrowserToolbar::Action::CustomizeToolbar, -1); }),
        separator,
        submenu("Tab Layout", std::move(layouts)), favorites, separator,
        sidebar, item("Show Bookmarks Sidebar", bookmarksSidebar, key("1", false, false, true)),
        item("Show Reading List Sidebar", readingSidebar, key("2", false, false, true)), separator,
        overview, item("Show Downloads", [](SafariumApp& app) { app.setDownloadsPopoverOpen(!app.bar_.downloads.isOpen()); }, key("l", false, true)), separator,
        item("Stop", [](SafariumApp& app) { app.bar_.onAction(BrowserToolbar::Action::Stop, app.bar_.selected); }, key(".")),
        item("Reload Page", [](SafariumApp& app) { app.reloadTabs(); }, key("r")),
        item("Reload Page From Origin", [](SafariumApp& app) { app.reloadTabs(true); }, key("r", false, true)), separator,
        std::move(reader), separator,
        item("Actual Size", [](SafariumApp& app) { app.applyZoomToActiveTab(100); }, key("0")),
        item("Zoom In", [](SafariumApp& app) { app.stepZoom(true); }, key("+")),
        item("Zoom Out", [](SafariumApp& app) { app.stepZoom(false); }, key("-")), separator,
        std::move(fullscreen)
    }});
    AppMenu history{"history", "History", MenuBarRole::None};
    history.onWillOpen = [weak, active, item, key, separator, reopen, submenu](auto& items) {
        items = {
            item("Show All History", [](SafariumApp& app) { app.openHistoryPage(); }, key("y")), separator,
            item("Back", [](SafariumApp& app) { app.stepHistory(false); }, key("[")),
            item("Forward", [](SafariumApp& app) { app.stepHistory(true); }, key("]")),
            item("Home", [](SafariumApp& app) { app.navigateActiveTab(app.settingsStore_.data().homepage); }, key("h", true)), separator
        };
        std::vector<AppMenuItem> closed;
        auto profile = weak.lock();
        auto* curApp = active();
        const bool blockedByPrivate = (curApp && curApp->privateMode_);
        if (profile && !blockedByPrivate) {
            auto labelFor = [](const ClosedTab& t) -> std::string {
                if (!t.title.empty()) return t.title;
                std::string host = BrowserSettingsStore::normalizeHost(t.address);
                return host.empty() ? t.address : host;
            };
            const auto& entries = curApp ? curApp->activeClosedEntries() : profile->recentlyClosedEntries;
            for (int i = 0; i < int(entries.size()); ++i) {
                const auto& entry = entries[i];
                if (entry.tabs.empty()) continue;
                auto makeClosedAction = [weak, active, i](std::string title, int subIdx = -1) {
                    AppMenuItem mi;
                    mi.title = std::move(title);
                    mi.onAction = [weak, active, i, subIdx] {
                        if (auto p = weak.lock())
                            SafariumApp::reopenProfileClosedEntry(p, i, subIdx, active());
                    };
                    mi.onValidate = [weak, active](AppMenuItemState& st) {
                        auto p = weak.lock();
                        auto* a = active();
                        st.enabled = p != nullptr && !(a && a->privateMode_);
                    };
                    return mi;
                };
                if (entry.kind == RecentlyClosedEntry::Kind::Tab) {
                    closed.push_back(makeClosedAction(labelFor(entry.tabs.front()), -1));
                } else if (entry.kind == RecentlyClosedEntry::Kind::Window) {
                    const std::string lead = labelFor(entry.tabs.front());
                    const size_t extra = entry.tabs.size() > 1 ? (entry.tabs.size() - 1) : 0;
                    const std::string hdr = extra > 0
                        ? (lead + " (and " + std::to_string(extra) + (extra == 1 ? " more tab)" : " more tabs)"))
                        : lead;
                    closed.push_back(makeClosedAction(hdr, -1));
                    for (int j = 0; j < int(entry.tabs.size()); ++j) {
                        closed.push_back(makeClosedAction("    " + labelFor(entry.tabs[j]), j));
                    }
                } else {
                    const std::string gname = entry.groupName.empty() ? "Tab Group" : entry.groupName;
                    const std::string hdr = gname + " (" + std::to_string(entry.tabs.size()) +
                                            (entry.tabs.size() == 1 ? " tab)" : " tabs)");
                    closed.push_back(makeClosedAction(hdr, -1));
                }
            }
        }
        if (closed.empty()) {
            AppMenuItem none;
            none.title = "No Recently Closed Tabs";
            none.enabled = false;
            closed.push_back(none);
        }
        items.push_back(submenu("Recently Closed", std::move(closed)));
        items.push_back(reopen);
        if (auto* app = active()) {
            if (!app->privateMode_) {
                items.push_back(separator);
                for (const auto& entry : app->activeHistoryStore().search("", 15))
                    items.push_back(item(entry.title.empty() ? entry.url : entry.title, [url = entry.url](SafariumApp& a) { a.navigateActiveTab(url); }));
            }
        }
        items.push_back(separator);
        items.push_back(item("Clear History…", [](SafariumApp& app) { app.setClearHistorySheetOpen(true); }));
    };
    history.onWillOpen(history.items);
    menu.menus.push_back(std::move(history));
    AppMenu bookmarks{"bookmarks", "Bookmarks", MenuBarRole::None};
    bookmarks.onWillOpen = [active, item, key, separator, submenu, bookmarksSidebar](auto& items) {
        items = {
            item("Show Start Page", [](SafariumApp& app) { app.navigateActiveTab(""); }, {}, "square.grid.3x3"), separator,
            item("Show Bookmarks", bookmarksSidebar, key("b", false, true)), separator,
            item("Add Bookmark…", [](SafariumApp& app) { app.bookmarkCurrentPage(); }, key("d")), separator,
            item("Add to Reading List", [](SafariumApp& app) {
                const auto& tab = app.bar_.tabs[app.bar_.selected];
                app.addToReadingList(tab.title, tab.address);
            }, key("d", true)), separator
        };
        std::vector<AppMenuItem> favorites;
        if (auto* app = active()) {
            for (const auto& entry : app->bookmarksStore_.inFolder(app->favoritesFolder_))
                favorites.push_back(item(entry.title, [url = entry.url](SafariumApp& a) { a.navigateActiveTab(url); }));
        }
        if (favorites.empty()) {
            AppMenuItem none;
            none.title = "No Favorites";
            none.enabled = false;
            favorites.push_back(none);
            items.push_back(submenu("Favorites", favorites));
        } else {
            items.push_back(submenu("Favorites", favorites));
            for (size_t i = 0; i < std::min<size_t>(12, favorites.size()); ++i) items.push_back(favorites[i]);
        }
    };
    bookmarks.onWillOpen(bookmarks.items);
    menu.menus.push_back(std::move(bookmarks));
    menu.menus.push_back({"extensions", "Extensions", MenuBarRole::None, {
        item("Chrome Web Store…", [](SafariumApp& app) { app.openChromeWebStore(); }, {}, "bag"),
        settings("Manage Extensions…", 4, {}, "puzzlepiece.extension"),
        item("Describe Extension…", [](SafariumApp& app) { app.openDescribePanel(); }), separator,
#ifdef __APPLE__
        item("Install Extension from Disk…", [](SafariumApp& app) { app.promptLocalExtension(true); })
#else
        item("Load Unpacked Extension…", [](SafariumApp& app) { app.promptLocalExtension(false); }),
        item("Install .crx / .zip Extension…", [](SafariumApp& app) { app.promptLocalExtension(true); })
#endif
    }});
    if (settingsStore_.data().showDevelopMenu) menu.menus.push_back({"develop", "Develop", MenuBarRole::None, {
        item("Show Web Inspector", [](SafariumApp& app) { app.openDevToolsForActiveTab(); }, key("i", false, true)), separator,
        settings("Developer Settings…", 9, {}, "wrench.and.screwdriver")
    }});
    std::vector<AppMenuItem> window = {
        role("Minimize", MenuBarRole::MinimizeWindow, key("m")),
        role("Zoom", MenuBarRole::ZoomWindow), separator,
        submenu("Arrange Tabs By", {
            item("Title", [](SafariumApp& app) { app.bar_.arrangeTabs(false); }),
            item("Website", [](SafariumApp& app) { app.bar_.arrangeTabs(true); })
        }),
        item("Show Previous Tab", [](SafariumApp& app) {
            int n = int(app.bar_.tabs.size()); if (n) app.selectTab((app.bar_.selected + n - 1) % n);
        }, MenuBarShortcut::custom("\t", false, true, false, true)),
        item("Show Next Tab", [](SafariumApp& app) {
            int n = int(app.bar_.tabs.size()); if (n) app.selectTab((app.bar_.selected + 1) % n);
        }, MenuBarShortcut::custom("\t", false, false, false, true)), separator,
        item("Duplicate Tab", [](SafariumApp& app) { app.duplicateTab(app.bar_.selected); }),
        item("Move Tab to New Window", [](SafariumApp& app) { app.moveTabsToWindow({app.bar_.selected}); }), separator,
        item("Mute This Tab", [](SafariumApp& app) { app.toggleMuteTab(app.bar_.selected); }, {}, "speaker.slash"),
        item("Mute Other Tabs", [](SafariumApp& app) {
            for (int i = 0; i < int(app.bar_.tabs.size()); ++i)
                if (i != app.bar_.selected && !app.isTabMuted(i)) app.toggleMuteTab(i);
        }, {}, "speaker.slash"), separator
    };
    for (int number = 1; number <= 9; ++number) {
        window.push_back(item(number == 9 ? "Select Last Tab" : "Select Tab " + std::to_string(number), [number](SafariumApp& app) {
            if (!app.settingsStore_.data().cmdNumberSwitch) return;
            int index = number == 9 ? int(app.bar_.tabs.size()) - 1 : number - 1;
            if (index >= 0 && index < int(app.bar_.tabs.size())) app.selectTab(index);
        }, key(std::to_string(number))));
    }
    window.push_back(separator);
    window.push_back(role("Bring All to Front", MenuBarRole::BringAllToFront));
    menu.menus.push_back({"window", "Window", MenuBarRole::WindowsMenu, std::move(window)});
    menu.menus.push_back({"help", "Help", MenuBarRole::HelpMenu, {settings(name + " Settings…", 0)}});

    refreshMenuAppearance();
    setMenuBarVisibility(MenuBarVisibility::AutoToggle);
    setApplicationMenuBar(std::move(menu));
}

} // namespace safarium
