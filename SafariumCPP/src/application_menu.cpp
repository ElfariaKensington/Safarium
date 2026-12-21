#include "safarium_app.hpp"
#include "download_dock.hpp"
#include <algorithm>
#include <set>
#include <string_view>
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#elif defined(_WIN32)
#include <windows.h>
#elif defined(__linux__)
#include <gio/gio.h>
#endif

namespace safarium {
using namespace lg;

static bool desktopPrefersDarkMenus() {
#ifdef __APPLE__
    auto value = CFPreferencesCopyAppValue(CFSTR("AppleInterfaceStyle"), kCFPreferencesCurrentApplication);
    const bool dark = value && CFEqual(value, CFSTR("Dark"));
    if (value) CFRelease(value);
    return dark;
#elif defined(_WIN32)
    DWORD light = 1, bytes = sizeof(light);
    return RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                        L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &bytes) == ERROR_SUCCESS && !light;
#elif defined(__linux__)
    if (const char* theme = g_getenv("GTK_THEME"))
        return std::string_view(theme).find("dark") != std::string_view::npos;
    auto* source = g_settings_schema_source_get_default();
    auto* schema = source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.interface", TRUE) : nullptr;
    if (!schema) return false;
    bool dark = false;
    if (g_settings_schema_has_key(schema, "color-scheme")) {
        auto* settings = g_settings_new_full(schema, nullptr, nullptr);
        auto* scheme = g_settings_get_string(settings, "color-scheme");
        dark = g_str_equal(scheme, "prefer-dark");
        g_free(scheme);
        g_object_unref(settings);
    }
    g_settings_schema_unref(schema);
    return dark;
#else
    return false;
#endif
}

void SafariumApp::refreshMenuAppearance() {
    profile_->darkMenus = desktopPrefersDarkMenus();
    MenuBarStyleConfig style;
    style.preferGlobalMenuOnLinux = true;
    if (darkMode_ || profile_->darkMenus) {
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
}

void SafariumApp::unregisterBrowserWindow() {
    auto& windows = profile_->browserWindows;
    std::erase(windows, this);
    if (profile_->activeBrowserWindow == this)
        profile_->activeBrowserWindow = windows.empty() ? nullptr : windows.back();
    if (profile_->activeKeyWindow == this)
        profile_->activeKeyWindow = profile_->activeBrowserWindow;
}

void SafariumApp::onWindowClosed() {
    unpublishAllDownloadDockProgress();
    if (primaryWindow_) saveSession();
    unregisterBrowserWindow();
    if (profile_->nativeLifecycle) closeWebTabs(false);
}

AppLifecycleConfig SafariumApp::configureNativeApplication() {
    profile_->nativeLifecycle = true;
    registerBrowserWindow();
    auto profile = profile_;
    profile->notifications.enableNativeNotifications();
    profile->aiGate->start();
    applyAppAppearance();

    AppLifecycleConfig lifecycle;
    lifecycle.keepAliveWithoutWindows = true;
    lifecycle.backgroundTickIntervalSeconds = .05f;
    lifecycle.onBackgroundTick = [profile, ranInBackground = false](float) mutable {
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
        } else ranInBackground = false;
        profile->notifications.tick(notificationTime());
    };
    lifecycle.onReopen = [profile](bool visible) {
        if (visible) return;
        if (auto* window = profile->activeBrowserWindow) {
            window->activateWindow();
            return;
        }
        auto child = std::make_shared<SafariumApp>(false, profile);
        child->openInitialTabs(false);
        child->primaryWindow_ = true;
        openApplicationWindow(child);
    };
    lifecycle.onWillTerminate = [profile] { profile->aiGate->stop(); profile->notifications.stop(); };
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
        if (window->privateLocked_ || window->auxiliaryWindow_ != AuxiliaryWindow::None) continue;
        window->windowCfg_.title = name + (window->privateMode_ ? " — Private Browsing" : "");
        window->setWindowTitle(window->windowCfg_.title);
    }
    installApplicationMenu();
}

void SafariumApp::installApplicationMenu() {
    const auto name = settingsStore_.data().effectiveAppName();
    std::weak_ptr<BrowserProfile> weak = profile_;
    auto active = [weak]() -> SafariumApp* {
        auto profile = weak.lock();
        auto* browser = profile ? profile->activeBrowserWindow : nullptr;
        return browser && !browser->privateLocked_ ? browser : nullptr;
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
    auto settings = [weak, active](std::string title, int pane, MenuBarShortcut shortcut = {}, std::string symbol = {}) {
        AppMenuItem menuItem;
        menuItem.title = std::move(title);
        menuItem.shortcut = std::move(shortcut);
        menuItem.symbol = std::move(symbol);
        menuItem.onAction = [weak, active, pane] {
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
    auto windowItem = [weak, key, active](bool privateMode) {
        AppMenuItem result;
        result.title = privateMode ? "New Private Window" : "New Window";
        result.shortcut = key("n", privateMode);
        result.onAction = [weak, active, privateMode] {
            if (auto profile = weak.lock()) {
                std::string sourcePage;
                if (auto* source = active(); source && source->privateMode_ == privateMode &&
                    source->bar_.selected >= 0 && source->bar_.selected < int(source->bar_.tabs.size()))
                    sourcePage = source->bar_.tabs[source->bar_.selected].address;
                auto child = std::make_shared<SafariumApp>(privateMode, profile);
                child->openInitialTabs(false, std::move(sourcePage));
                if (profile->browserWindows.size() == 1 && !privateMode) child->primaryWindow_ = true;
                openApplicationWindow(child);
            }
        };
        return result;
    };
    auto reopen = item("Reopen Last Closed Tab", [](SafariumApp& app) { app.reopenLastClosedTab(); }, key("t", true));
    reopen.onValidate = [active](AppMenuItemState& state) {
        auto* app = active();
        state.enabled = app && !app->bar_.recentlyClosed.empty();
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
    browserImport.onWillOpen = [item](auto& children) {
        children.clear();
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
            if (app->auxiliaryWindow_ != AuxiliaryWindow::None) app->closeWindow();
            else app->closeTab(app->bar_.selected);
        }
    };
    closeTab.onValidate = [activeKey](AppMenuItemState& state) {
        state.enabled = activeKey() != nullptr;
    };
    AppMenuItem closeWindow = role("Close Window", MenuBarRole::CloseWindow, key("w", true));
    closeWindow.onAction = [activeKey] {
        if (auto* app = activeKey()) app->closeWindow();
    };
    closeWindow.onValidate = [activeKey](AppMenuItemState& state) {
        state.enabled = activeKey() != nullptr;
    };
    menu.menus.push_back({"file", "File", MenuBarRole::None, {
        windowItem(false), windowItem(true),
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
        item("Share…", [](SafariumApp& app) { app.openShareMenu(); }, {}, "square.and.arrow.up"),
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
    auto sidebar = item("Show Sidebar", [](SafariumApp& app) { app.setSidebarOpen(!app.sidebarOpen_); }, key("l", true));
    sidebar.onValidate = [active](AppMenuItemState& state) {
        auto* app = active();
        state.enabled = app != nullptr;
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
    auto bookmarksSidebar = [](SafariumApp& app) { app.setSidebarMode(SidebarMode::Bookmarks); app.setSidebarOpen(true); };
    auto readingSidebar = [](SafariumApp& app) { app.setSidebarMode(SidebarMode::ReadingList); app.setSidebarOpen(true); };
#ifdef __APPLE__
    // The system ToggleFullScreen role targets the NSWindow directly. On
    // watch pages let YouTube request HTML fullscreen for its own player.
    auto videoTab = [](SafariumApp& app) -> WebTab* {
        const int index = app.bar_.selected;
        if (index < 0 || index >= int(app.webTabs_.size()) || app.bar_.editing() ||
            app.tabOverviewOpen_ || app.isWindowFullscreen()) return nullptr;
        const auto& url = app.bar_.tabs[index].address;
        if (!url.starts_with("https://www.youtube.com/watch?") &&
            !url.starts_with("https://youtube.com/watch?")) return nullptr;
        return app.webTabs_[index].tab.get();
    };
    auto fullscreen = item("Enter Full Screen", [videoTab](SafariumApp& app) {
        if (app.fullscreenHost_ && app.fullscreenHost_->isFullscreenActive()) {
            const int index = app.findTabIndexBySlotId(app.fullscreenHost_->fullscreenTabSlotId());
            if (index >= 0) app.fullscreenHost_->requestUserExit(app.webTabs_[index].tab.get());
        } else if (auto* tab = videoTab(app)) {
            tab->setFocus(true);
            tab->sendKeyEvent('F', 'f', true, 0, 3);
            tab->sendKeyEvent('F', 'f', false, 0, 3);
        } else {
            app.setWindowFullscreen(!app.isWindowFullscreen());
        }
    }, key("f", false, false, true));
    fullscreen.onValidate = [active, videoTab](AppMenuItemState& state) {
        auto* app = active();
        state.enabled = app != nullptr;
        if (!app) return;
        if (app->isWindowFullscreen() || (app->fullscreenHost_ && app->fullscreenHost_->isFullscreenActive()))
            state.title = "Exit Full Screen";
        else
            state.title = videoTab(*app) ? "Enter Video Full Screen" : "Enter Full Screen";
    };
#else
    auto fullscreen = role("Enter Full Screen", MenuBarRole::ToggleFullScreen, key("f", false, false, true));
#endif
    menu.menus.push_back({"view", "View", MenuBarRole::None, {
        item("Customize Toolbar…", [](SafariumApp& app) { app.bar_.onAction(BrowserToolbar::Action::CustomizeToolbar, -1); }), separator,
        submenu("Tab Layout", std::move(layouts)), favorites, separator,
        sidebar, item("Show Bookmarks Sidebar", bookmarksSidebar, key("1", false, false, true)),
        item("Show Reading List Sidebar", readingSidebar, key("2", false, false, true)), separator,
        overview, item("Show Downloads", [](SafariumApp& app) { app.setDownloadsPopoverOpen(!app.bar_.downloads.isOpen()); }, key("l", false, true)), separator,
        item("Stop", [](SafariumApp& app) { app.bar_.onAction(BrowserToolbar::Action::Stop, app.bar_.selected); }, key(".")),
        item("Reload Page", [](SafariumApp& app) { app.reloadTabs(); }, key("r")),
        item("Reload Page From Origin", [](SafariumApp& app) { app.reloadTabs(true); }, key("r", true)), separator,
        item("Actual Size", [](SafariumApp& app) { app.applyZoomToActiveTab(100); }, key("0")),
        item("Zoom In", [](SafariumApp& app) { app.stepZoom(true); }, key("+")),
        item("Zoom Out", [](SafariumApp& app) { app.stepZoom(false); }, key("-")), separator,
        std::move(fullscreen)
    }});
    AppMenu history{"history", "History", MenuBarRole::None};
    history.onWillOpen = [active, item, key, separator, reopen, submenu](auto& items) {
        items = {
            item("Show All History", [](SafariumApp& app) { app.openHistoryPage(); }, key("y")), separator,
            item("Back", [](SafariumApp& app) { app.stepHistory(false); }, key("[")),
            item("Forward", [](SafariumApp& app) { app.stepHistory(true); }, key("]")),
            item("Home", [](SafariumApp& app) { app.navigateActiveTab(app.settingsStore_.data().homepage); }, key("h", true)), separator
        };
        std::vector<AppMenuItem> closed;
        if (auto* app = active()) {
            for (int i = 0; i < int(app->bar_.recentlyClosed.size()); ++i) {
                const auto& tab = app->bar_.recentlyClosed[i];
                closed.push_back(item(tab.title.empty() ? tab.address : tab.title, [i](SafariumApp& a) { a.reopenClosedTab(i); }));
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
                for (const auto& entry : app->historyStore_.search("", 15))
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
            for (const auto& entry : app->bookmarksStore_.inFolder("Favorites"))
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
        item("Load Unpacked Extension…", [](SafariumApp& app) { app.promptLocalExtension(false); }),
        item("Install .crx / .zip Extension…", [](SafariumApp& app) { app.promptLocalExtension(true); })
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
