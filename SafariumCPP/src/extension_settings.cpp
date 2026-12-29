#include "safarium_app.hpp"
#include "local_extension_install.hpp"
#include "described_extension_installation.hpp"
#ifdef __APPLE__
#include "extension_runtime_mac.hpp"
#endif
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <ctime>
#include <sstream>

namespace safarium {
using namespace lg;
namespace fs = std::filesystem;
namespace {
bool isLocal(const InstalledExtension& ext) {
    const auto name = fs::path(std::u8string(ext.path.begin(), ext.path.end())).filename().string();
    return !name.starts_with("crx-") && !name.starts_with("cws-");
}

bool isDescribedExtension(const InstalledExtension& ext) {
    std::error_code ec;
    return fs::is_regular_file(fs::path(std::u8string(ext.path.begin(), ext.path.end())) /
                               DescribedExtensionDraft::metadataFilename, ec);
}

std::string extensionCreationDate(double installedAt) {
    if (installedAt <= 0) return {};
    const auto time = static_cast<std::time_t>(installedAt);
    std::tm date{};
#ifdef _WIN32
    if (localtime_s(&date, &time)) return {};
#else
    if (!localtime_r(&time, &date)) return {};
#endif
    char month[32]{};
    if (!std::strftime(month, sizeof(month), "%B %Y", &date)) return {};
    return "Created on " + std::to_string(date.tm_mday) + " " + month;
}

std::string formatShortcutDisplay(const std::string& raw) {
#ifdef __APPLE__
    // Chromium already formats active macOS bindings with modifier glyphs.
    // Byte-wise case conversion can corrupt those UTF-8 sequences.
    if (raw.find('+') == std::string::npos) return raw;
    bool control = false, option = false, shift = false, command = false;
    std::string key;
    size_t start = 0;
    while (start < raw.size()) {
        size_t plus = raw.find('+', start);
        std::string part = raw.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        while (!part.empty() && std::isspace(static_cast<unsigned char>(part.front()))) part.erase(part.begin());
        while (!part.empty() && std::isspace(static_cast<unsigned char>(part.back()))) part.pop_back();
        std::string low = part;
        for (char& c : low) c = char(std::tolower(static_cast<unsigned char>(c)));
        if (low == "macctrl" || low == "control") control = true;
        else if (low == "alt" || low == "option") option = true;
        else if (low == "shift") shift = true;
        else if (low == "command" || low == "cmd" || low == "ctrl") command = true;
        else {
            key = part;
            for (char& c : key) c = char(std::toupper(static_cast<unsigned char>(c)));
        }
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    std::string mods;
    if (control) mods += "⌃";
    if (option) mods += "⌥";
    if (shift) mods += "⇧";
    if (command) mods += "⌘";
    return mods + key;
#else
    return raw;
#endif
}

using Bindings = std::vector<std::pair<std::string, std::string>>;

void syncExtensionDetails(const std::shared_ptr<ExtensionDetailState>& state,
                          const std::shared_ptr<BrowserProfile>& profile,
                          std::string access = {}, Bindings bindings = {}, const std::string& host = {}) {
    if (!state || state->pending || !WebEngine::shared().isAvailable()) return;
    state->pending = true;
    const bool writing = !access.empty() || !bindings.empty();
    WebEngine::shared().extensionDetails(state->id, access, bindings,
        [state, profile, writing](bool ok, std::string result) {
            state->pending = false;
            Json details;
            if (!ok || !Json::parse(result, details)) {
                if (writing) {
                    profile->extensionManagementError = ok || result.empty() ? "Could not update extension settings." : result;
                    // A multi-command restore may have partially completed.
                    syncExtensionDetails(state, profile);
                }
                return;
            }
            state->access = details.get("access").asString();
            state->hosts.clear();
            for (const auto& site : details.get("hosts").aval)
                state->hosts.push_back({site.get("host").asString(), site.get("granted").asBool()});
            state->bindings.clear();
            for (const auto& pair : details.get("bindings").aval)
                if (pair.aval.size() == 2) state->bindings[pair.aval[0].asString()] = pair.aval[1].asString();
            state->available = true;
        }, host);
}

std::string shortcutFromKey(const InputEvent& ev) {
    auto ch = static_cast<unsigned char>(ev.ch);
#ifdef __APPLE__
    // AppKit's charactersIgnoringModifiers still includes Shift (e.g. ⇧9 is '(').
    if (ev.shift && !std::isalnum(ch)) {
        constexpr uint32_t digits[] = {29, 18, 19, 20, 21, 23, 22, 26, 28, 25};
        for (int i = 0; i < 10; ++i)
            if (ev.keyCode == digits[i]) ch = '0' + i;
    }
#endif
    if (!std::isalnum(ch) || !(ev.cmd || ev.ctrl || ev.alt)) return {};
    std::string key;
#ifdef __APPLE__
    if (ev.cmd) key += "Command+";
    if (ev.ctrl) key += "MacCtrl+";
#else
    if (ev.ctrl || ev.cmd) key += "Ctrl+";
#endif
    if (ev.alt) key += "Alt+";
    if (ev.shift) key += "Shift+";
    return key + char(std::toupper(ch));
}

float extBtnWidth(Renderer* renderer, const std::string& label, float minW = 72.f) {
    if (!renderer) return std::max(minW, float(label.size()) * 7.5f + 24.f);
    return std::ceil(std::max(minW, renderer->measureTextWidth(label, 13.f, FontWeight::Regular) + 26.f));
}
} // namespace

#ifdef __APPLE__
bool SafariumApp::handleExtensionShortcut(const InputEvent& ev) {
    if (extensions::shortcuts().empty() || !(ev.cmd || ev.ctrl || ev.alt) ||
        auxiliaryWindow_ != AuxiliaryWindow::None || privateLocked_ || welcome_ ||
        tabOverviewOpen_ || overviewAnimating_ || hasActiveGlassOverlay() || findBarFocused_ ||
        bookmarkSearchFocused_ || historySearchFocused_ || isFileDialogOpen() ||
        (profile_->nativeLifecycle && profile_->activeKeyWindow != this)) return false;
    const auto key = formatShortcutDisplay(shortcutFromKey(ev));
    if (key.empty()) return false;
    for (const auto& binding : extensions::shortcuts()) {
        if (binding.key != key) continue;
        const auto& installed = extensionStore_.extensions();
        auto ext = std::find_if(installed.begin(), installed.end(), [&](const auto& item) {
            return item.id == binding.id;
        });
        if (ext == installed.end() || !ext->enabled || profile_->pendingExtensionChanges.contains(ext->id) ||
            (privateMode_ ? !ext->allowInPrivate : !profile_->profiles.isExtensionEnabled(activeProfileId_, ext->id)))
            continue;
        if (extensions::repeatingShortcut()) return true;
        const auto& name = binding.command;
        if (!ext->popupPath.empty() &&
            (name == "_execute_action" || name == "_execute_browser_action" || name == "_execute_page_action")) {
            auto slot = std::find(toolbarExtIDs_.begin(), toolbarExtIDs_.end(), ext->id);
            if (slot == toolbarExtIDs_.end()) {
                // A hidden toolbar item can still have an assigned shortcut.
                if (bar_.selected < 0 || bar_.selected >= int(bar_.tabs.size())) return false;
                auto anchor = bar_.tabRect(bar_.selected);
                if (anchor.w <= 0) return false;
                return showNativeExtensionPanel(*ext, anchor);
            }
            setExtensionPopoverIdx(int(slot - toolbarExtIDs_.begin()));
            return true;
        }
        if (bar_.selected < 0 || bar_.selected >= int(webTabs_.size()) || !bar_.tabs[bar_.selected].isWebPage())
            return false;
        auto& slot = webTabs_[bar_.selected];
        if (!slot.tab) return false;
        // A key can arrive between selection and the next paint.
        extensions::setTab(slot.tab->browserIdentifier(), slot.url, slot.pageTitle, privateMode_, slot.isLoading, slot.frame);
        return extensions::sendCommand(ext->id, name, privateMode_);
    }
    return false;
}
#endif

void SafariumApp::promptLocalExtension(bool archive) {
    if (privateLocked_ || fileDialogPending() || profile_->localExtensionInstall) return;
    FileDialogOptions options;
#ifdef __APPLE__
    (void)archive;
    options.mode = FileDialogMode::OpenFilesAndFolders;
    options.title = "Install Extension (.crx, .zip, or unpacked folder)";
    options.filters = {{"Extension Package", {"crx", "zip"}}};
#else
    options.mode = archive ? FileDialogMode::OpenFiles : FileDialogMode::OpenFolders;
    options.title = archive ? "Install Chrome Extension (.crx / .zip)" : "Load Unpacked Extension";
    if (archive) options.filters = {{"Chrome Extension", {"crx", "zip"}}};
#endif
    std::weak_ptr<BrowserProfile> weak = profile_;
    if (!showFileDialog(std::move(options), [weak](FileDialogResult result) {
        auto profile = weak.lock();
        if (!profile || result.status != FileDialogStatus::Accepted || result.paths.empty() ||
            profile->localExtensionInstall) return;
        const auto& path = result.paths.front();
        auto registry = std::shared_ptr<ExtensionRegistryStore>(profile, &profile->extensions);
        profile->localExtensionInstall = std::make_shared<LocalExtensionInstall>(
            fs::path(std::u8string(path.begin(), path.end())), std::move(registry), [weak] {
                if (auto profile = weak.lock()) ++profile->extensionsRevision;
            });
        profile->localExtensionInstall->advance();
    })) profile_->extensionManagementError = "The extension file chooser could not be opened.";
}

void SafariumApp::openChromeWebStore() {
    auto* browser = auxiliaryWindow_ == AuxiliaryWindow::None && !privateMode_ ? this : nullptr;
    if (!browser) for (auto* candidate : profile_->browserWindows)
        if (!candidate->privateMode_) { browser = candidate; break; }
    if (browser) {
        browser->activateWindow();
        browser->bar_.newTab();
        browser->navigateActiveTab("https://chromewebstore.google.com/");
    } else {
        auto child = std::make_shared<SafariumApp>(false, profile_);
        if (openWindow(child, WindowKind::Independent)) child->navigateActiveTab("https://chromewebstore.google.com/");
    }
}

void SafariumApp::tickExtensionInstall() {
    if (auto job = profile_->localExtensionInstall) {
        job->advance();
        if (job->finished()) {
            if (!job->error().empty()) profile_->extensionManagementError = job->error();
            profile_->localExtensionInstall.reset();
        }
    }
    if (privateLocked_ || !bar_.active() || extensionManagementAlert_.isOpen() ||
        profile_->extensionManagementError.empty()) return;
    AlertOptions options;
    options.severity = AlertSeverity::Warning;
    options.headline = "Could Not Complete Extension Operation";
    options.informativeText = std::move(profile_->extensionManagementError);
    profile_->extensionManagementError.clear();
    options.actions = {{1, "OK", AlertActionRole::Default}};
    extensionManagementAlert_.present(std::move(options), [](AlertResult) {});
}

void SafariumApp::confirmExtensionAction(const InstalledExtension& ext, bool clearStorage) {
    if (isPermissionDialogOpen() || extensionManagementAlert_.isOpen() || profile_->pendingExtensionChanges.contains(ext.id)) return;
    const std::string action = clearStorage ? "Clear Storage" : isDescribedExtension(ext) ? "Delete" : "Uninstall";
    const auto question = action + (clearStorage ? " for “" : " “") + ext.name + "”?";
    const std::string detail = clearStorage
        ? "All locally stored preferences, cached data, and IndexedDB storage for this extension will be removed."
        : ("This will remove the extension and its local files from " + settingsStore_.data().effectiveAppName() + ".");
    AlertOptions options;
    options.headline = question;
    options.informativeText = detail;
    options.actions = {{1, action, AlertActionRole::Destructive}, {2, "Cancel", AlertActionRole::Cancel}};
    extensionManagementAlert_.present(std::move(options), [this, profile = profile_, ext, clearStorage](AlertResult result) {
        if (result.kind != AlertResultKind::Action || result.actionID != 1 ||
            !profile->pendingExtensionChanges.insert(ext.id).second) return;
        auto done = [this, profile, id = ext.id, clearStorage](bool ok, std::string error) {
            profile->pendingExtensionChanges.erase(id);
            ++profile->extensionsRevision;
            if (ok && !clearStorage && describedPreview_ && describedPreview_->installedID == id) {
                describedPreview_.reset();
                resizeWebTabs();
            }
            if (!ok) profile->extensionManagementError = error.empty() ? "The extension operation failed." : std::move(error);
        };
        auto& engine = WebEngine::shared();
        if (!clearStorage) {
            const auto path = fs::path(std::u8string(ext.path.begin(), ext.path.end()));
            if (auto draft = DescribedExtensionInstallation::read(path)) {
                auto registry = std::shared_ptr<ExtensionRegistryStore>(profile, &profile->extensions);
                DescribedExtensionInstallation::remove(*draft, ext.id, std::move(registry), done);
                return;
            }
            engine.uninstallExtension(ext.id, [profile, ext, done](bool ok, std::string error) {
                if (!ok) { done(false, std::move(error)); return; }
                if (!profile->extensions.removeInstalled(ext.id)) { done(false, "Could not update the extension registry."); return; }
                auto path = fs::path(std::u8string(ext.path.begin(), ext.path.end()));
                std::error_code ec;
                if (managedExtensionDirectory(path)) fs::remove_all(path, ec);
                done(!ec, ec.message());
            });
            return;
        }
        auto remove = [ext, done](bool ok, std::string error) {
            if (!ok) { done(false, std::move(error)); return; }
            bool cleared = removeLocalExtensionStorage(ext.id);
            if (!ext.enabled) { done(cleared, cleared ? "" : "Could not clear extension storage."); return; }
            WebEngine::shared().setExtensionEnabled(ext.id, true, [done, cleared](bool restored, std::string message) {
                done(cleared && restored, cleared ? std::move(message) : "Could not clear extension storage.");
            });
        };
        if (ext.enabled) engine.setExtensionEnabled(ext.id, false, std::move(remove));
        else remove(true, {});
    });
}

std::shared_ptr<ExtensionDetailState> SafariumApp::extensionDetailsFor(const std::string& id) {
    auto& state = settingsUI_.extDetails;
    if (!state || state->id != id || state->revision != profile_->extensionsRevision) {
        state = std::make_shared<ExtensionDetailState>();
        state->id = id;
        state->revision = profile_->extensionsRevision;
        syncExtensionDetails(state, profile_);
    }
    return state;
}

void SafariumApp::updateExtensionAccess(const std::string& host, bool allow) {
    const auto state = settingsUI_.extDetails;
    if (!state || state->id != settingsUI_.websiteExtensionID || state->pending || state->access.empty()) return;
    if (host.empty() && (state->access == "ON_ALL_SITES") == allow) return;
    if (!host.empty() && state->access == "ON_ALL_SITES") {
        if (allow) return;
        // Chromium cannot withhold just one host while granting every other host.
        AlertOptions alert;
        alert.headline = "Change access to Ask for all websites?";
        alert.informativeText = "To ask before accessing " + host +
            ", this extension must first ask on every website. You can then allow individual sites.";
        alert.actions = {{1, "Change to Ask", AlertActionRole::Default}, {2, "Cancel", AlertActionRole::Cancel}};
        extensionManagementAlert_.present(std::move(alert), [state, profile = profile_](AlertResult result) {
            if (result.kind == AlertResultKind::Action && result.actionID == 1)
                syncExtensionDetails(state, profile, "ON_CLICK");
        });
        return;
    }
    syncExtensionDetails(state, profile_, allow ? "ON_ALL_SITES" : "ON_CLICK", {}, host);
}

bool SafariumApp::extensionSettingsInput(const InputEvent& ev) {
    if (addExtensionsMenu_.isOpen()) {
        int action = addExtensionsMenu_.input(ev);
        if (action == 1) openChromeWebStore();
        if (action == 2) promptLocalExtension(false);
        if (action == 3) promptLocalExtension(true);
        if (action == 4) openDescribePanel();
        return true;
    }
    Vec2 point{ev.x, ev.y};
    if (ev.type == InputEvent::Cancel || ev.type == InputEvent::FocusLost) {
        extensionAddPressed_ = false;
        settingsUI_.extCheckPressedId.clear();
    }
    if (ev.type == InputEvent::MouseDown && extensionAddRow_.contains(point)) {
        extensionAddPressed_ = true;
        return true;
    }
    if (ev.type == InputEvent::MouseUp && extensionAddPressed_) {
        extensionAddPressed_ = false;
        if (extensionAddRow_.contains(point)) {
            std::vector<ContextMenu::Item> addItems = {
                {"Chrome Web Store…", 1},
                {"Describe Extension…", 4, !privateMode_ && WebEngine::shared().isAvailable()},
                {"", 0},
#ifdef __APPLE__
                {"Install Extension from Disk…", 3}
#else
                {"Load Unpacked Extension…", 2},
                {"Install .crx / .zip Extension…", 3}
#endif
            };
            const float addMenuW = measureContextMenuWidth(addExtensionsMenu_, addItems, rendererRef_);
            addExtensionsMenu_.open({extensionAddRow_.x + 8, extensionAddRow_.bottom() + 4},
                                    std::move(addItems), vpW_, vpH_, true, addMenuW);
        }
        return true;
    }

    const auto& exts = extensionStore_.extensions();
    const auto selected = std::find_if(exts.begin(), exts.end(),
                                       [&](const auto& ext) { return ext.id == settingsSelectedExtID_; });

    // Stateful native .glass capsule buttons & Checkbox in the detail pane
    if (selected != exts.end()) {
        const auto ext = *selected;
        const auto state = settingsUI_.extDetails;
        if (!state || state->id != ext.id) return false;
        if (ev.type == InputEvent::FocusLost || ev.type == InputEvent::Cancel ||
            ev.type == InputEvent::Scroll || ev.type == InputEvent::MouseDown) {
            state->record({}, prefersReducedMotion());
            state->pressed.clear();
        }
        settingsUI_.extUninstallBtn.config.onClick = [this, ext] { confirmExtensionAction(ext, false); };
        settingsUI_.extClearStorageBtn.config.onClick = [this, ext] { confirmExtensionAction(ext, true); };
        settingsUI_.extEditBtn.config.onClick = [this, ext] { openDescribedEditor(ext); };
        if (settingsUI_.extUninstallBtn.frame.w > 0 && settingsUI_.extUninstallBtn.input(ev)) return true;
        if (settingsUI_.extClearStorageBtn.frame.w > 0 && settingsUI_.extClearStorageBtn.input(ev)) return true;
        if (settingsUI_.extEditBtn.frame.w > 0 && settingsUI_.extEditBtn.input(ev)) return true;
        settingsUI_.extProfilesBtn.config.onClick = [this] {
            setSettingsTab(11);
            profilesSettingsPane_.showExtensions();
        };
        const bool inBody = extensionDetailScroll_.frame.contains(point);
        settingsUI_.extWebsitesBtn.config.onClick = [this, id = ext.id] {
            settingsUI_.websiteExtensionID = id;
            settingsUI_.revealWebsiteExtension = true;
            resetWebsitePolicyControls();
            setSettingsTab(3);
        };
        if (ev.type == InputEvent::MouseMove || ev.type == InputEvent::PointerLeave ||
            ev.type == InputEvent::Scroll || ev.type == InputEvent::Cancel || ev.type == InputEvent::FocusLost) {
            const bool inside = inBody && ev.type == InputEvent::MouseMove;
            for (const auto& row : state->rows) {
                auto& f = state->feedback[row.command];
                const bool hovered = inside && row.field.contains(point) && state->bindings.contains(row.command);
                const bool clear = inside && row.clear.contains(point) && state->bindings.contains(row.command) &&
                                   !state->bindings.at(row.command).empty();
                if (hovered != f.hovered) f.hover.animateTo(hovered, {.13f, Animation::easeOut()}, prefersReducedMotion());
                if (clear != f.clearHovered) f.clear.animateTo(clear, {.13f, Animation::easeOut()}, prefersReducedMotion());
                f.hovered = hovered;
                f.clearHovered = clear;
            }
        }
        settingsUI_.extRestoreBtn.config.onClick = [this, state] {
            Bindings reset;
            for (const auto& row : state->rows) {
                auto current = state->bindings.find(row.command);
                if (current != state->bindings.end() &&
                    formatShortcutDisplay(current->second) != formatShortcutDisplay(row.defaultKey))
                    reset.emplace_back(row.command, row.defaultKey);
            }
            if (!reset.empty()) syncExtensionDetails(state, profile_, {}, std::move(reset));
        };
        if (!state->recording.empty() && ev.type == InputEvent::KeyDown) {
            if (ev.keyCode == KeyCode::Escape) state->record({}, prefersReducedMotion());
            else {
                auto key = shortcutFromKey(ev);
                if (!key.empty() || ev.keyCode == KeyCode::Backspace || ev.keyCode == KeyCode::ForwardDelete) {
                    syncExtensionDetails(state, profile_, {}, {{state->recording, key}});
                    state->record({}, prefersReducedMotion());
                }
            }
            return true;
        }
        if (inBody && !state->pending && ev.type == InputEvent::MouseDown) {
            for (const auto& row : state->rows) {
                if (!state->bindings.contains(row.command)) continue;
                if (row.field.contains(point)) { state->record(row.command, prefersReducedMotion()); return true; }
                if (row.clear.contains(point) && !state->bindings.at(row.command).empty()) {
                    state->pressed = row.command;
                    return true;
                }
            }
        }
        if (!state->pressed.empty() && ev.type == InputEvent::MouseUp) {
            for (const auto& row : state->rows)
                if (inBody && row.command == state->pressed && row.clear.contains(point))
                    syncExtensionDetails(state, profile_, {}, {{row.command, ""}});
            state->pressed.clear();
            return true;
        }
        if (inBody || ev.type != InputEvent::MouseDown) {
            for (auto* button : {&settingsUI_.extProfilesBtn, &settingsUI_.extWebsitesBtn, &settingsUI_.extRestoreBtn})
                if (button->frame.w > 0 && button->input(ev)) return true;
        }
        settingsUI_.extPrivateCheck.onChange = [this, ext](bool allowed) {
            const bool isDescribed = isDescribedExtension(ext);
            if (!ext.supportsPrivate && !isDescribed) return;
            if (!profile_->pendingExtensionChanges.insert(ext.id).second) return;
            if (allowed && isDescribed && !ext.supportsPrivate) {
                Json mv;
                const std::string manifestPath = ext.path + "/manifest.json";
                if (Json::loadFile(manifestPath, mv) && mv.isObject()) {
                    mv["incognito"] = "spanning";
                    Json::saveFile(manifestPath, mv);
                }
            }
            WebEngine::shared().setExtensionPrivateAccess(ext.id, allowed,
                [profile = profile_, id = ext.id, allowed](bool ok, std::string error) {
                    if (ok && profile->extensions.setAllowInPrivate(id, allowed)) ++profile->extensionsRevision;
                    else if (ok) WebEngine::shared().setExtensionPrivateAccess(id, !allowed, {});
                    else profile->extensionManagementError = std::move(error);
                    profile->pendingExtensionChanges.erase(id);
                });
        };
        if (settingsUI_.extPrivateCheck.frame.w > 0 &&
            (ev.type != InputEvent::MouseDown || inBody) &&
            settingsUI_.extPrivateCheck.input(ev)) return true;
    }

    // Sidebar checkbox MouseDown-capture / MouseUp-commit
    if (!settingsUI_.extCheckPressedId.empty()) {
        if (ev.type == InputEvent::MouseMove) return true;
        if (ev.type == InputEvent::MouseUp) {
            const std::string pressedId = std::move(settingsUI_.extCheckPressedId);
            settingsUI_.extCheckPressedId.clear();
            for (const auto& [id, row] : extensionSettingsRows_) {
                if (id != pressedId) continue;
                Rect hitBox{row.x + 4.f, row.y + 4.f, 26.f, row.h - 8.f};
                if (extensionSettingsScroll_.frame.contains(point) && hitBox.contains(point)) {
                    auto it = std::find_if(exts.begin(), exts.end(), [&](const auto& ext) { return ext.id == id; });
                    if (it != exts.end() && profile_->pendingExtensionChanges.insert(id).second) {
                        bool enabled = !it->enabled;
                        WebEngine::shared().setExtensionEnabled(id, enabled,
                            [profile = profile_, id, enabled](bool ok, std::string error) {
                                if (ok && profile->extensions.setEnabled(id, enabled)) ++profile->extensionsRevision;
                                else if (ok) WebEngine::shared().setExtensionEnabled(id, !enabled, {});
                                else profile->extensionManagementError = std::move(error);
                                profile->pendingExtensionChanges.erase(id);
                            });
                    }
                }
                break;
            }
            return true;
        }
    }

    if (extensionSettingsScroll_.input(ev) || extensionDetailScroll_.input(ev)) return true;
    if (ev.type != InputEvent::MouseDown) return false;
    for (const auto& [id, row] : extensionSettingsRows_) {
        if (!extensionSettingsScroll_.frame.contains(point) || !row.contains(point)) continue;
        Rect checkHit{row.x + 4.f, row.y + 4.f, 26.f, row.h - 8.f};
        if (checkHit.contains(point)) {
            settingsUI_.extCheckPressedId = id;
            return true;
        }
        if (settingsSelectedExtID_ != id) extensionDetailScroll_.scrollTo({});
        settingsSelectedExtID_ = id;
        settingsSelectedExtIdx_ = int(std::find_if(exts.begin(), exts.end(),
            [&](const auto& entry) { return entry.id == id; }) - exts.begin());
        return true;
    }
    return false;
}

void SafariumApp::drawExtensionSettingsPane(const ElementContext& ctx, DrawList& out, const ThemeColors& tc, Rect pane) {
    auto rect = [&](Rect r, float radius, Vec4 fill, Vec4 border = {}, float stroke = 0.f) {
        out.uiOverlayRects.push_back(makeRectCmd(ctx, r, radius, fill, border, stroke));
    };
    auto text = [&](const std::string& s, float x, float y, float size, FontWeight weight,
                    Vec4 color, int align = 0, Vec4 clip = {}) {
        putTextCmd(ctx, out, s, x, y, size, weight, color, align, 2, clip);
    };
    auto icon = [&](const InstalledExtension& ext, Rect r, float cornerR, float opacity = 1.f, Vec4 fallbackCol = {}) {
        auto it = images_.find("ext_ico:" + ext.id);
        if (it != images_.end() && it->second) {
            ImageStyle style;
            style.layer = ImageLayer::Overlay;
            style.scale = ImageScale::Fit;
            style.radius = cornerR;
            style.opacity = opacity;
            out.drawImage(it->second, r, style);
        } else {
            Vec4 col = fallbackCol.w > 0.f ? fallbackCol : tc.textSecondary;
            col.w *= opacity;
            text("sf:puzzlepiece.extension.fill", r.center().x, r.center().y, r.w * .62f, FontWeight::Medium, col, 1);
        }
    };

    const Rect left{pane.x + 18.f, pane.y + 110.f, 218.f, pane.h - 156.f};
    const Rect right{left.right() + 14.f, left.y, pane.right() - 18.f - left.right() - 14.f, left.h};
    drawSettingsGlassPanel(ctx, out, left);
    drawSettingsGlassPanel(ctx, out, right);

    extensionAddRow_ = {left.x + 6.f, left.y + 6.f, left.w - 12.f, 36.f};
    if (extensionAddRow_.contains(ctx.mouse)) {
        rect(extensionAddRow_, 9.f,
             ctx.darkMode ? Vec4::hex(0xffffff, extensionAddPressed_ ? .16f : .08f)
                          : Vec4::hex(0, extensionAddPressed_ ? .12f : .05f));
    }
    text("sf:puzzlepiece.extension.fill", extensionAddRow_.center().x - 50.f, extensionAddRow_.center().y,
         15.f, FontWeight::Medium, tc.textSecondary, 1);
    text("Add Extensions", extensionAddRow_.center().x - 36.f, extensionAddRow_.center().y,
         13.f, FontWeight::Medium, tc.textPrimary);
    rect({left.x + 10.f, extensionAddRow_.bottom() + 4.f, left.w - 20.f, 1.f}, 0.f, tc.separator);

    extensionSettingsScroll_.frame = {left.x + 6.f, left.y + 51.f, left.w - 12.f, left.h - 57.f};
    extensionSettingsScroll_.showsIndicators = true;
    extensionSettingsRows_.clear();
    settingsUI_.extProfilesBtn.frame = {};
    settingsUI_.extWebsitesBtn.frame = {};
    settingsUI_.extRestoreBtn.frame = {};
    settingsUI_.extUninstallBtn.frame = {};
    settingsUI_.extClearStorageBtn.frame = {};
    settingsUI_.extEditBtn.frame = {};
    settingsUI_.extPrivateCheck.frame = {};
    extensionDetailScroll_.frame = {};

    const auto& exts = extensionStore_.extensions();
    auto selected = std::find_if(exts.begin(), exts.end(),
                                 [&](const auto& ext) { return ext.id == settingsSelectedExtID_; });
    if (selected == exts.end()) {
        extensionDetailScroll_.scrollTo({});
        selected = exts.begin();
        settingsSelectedExtID_ = selected == exts.end() ? "" : selected->id;
    }

    float groups = 0.f;
    for (bool local : {true, false})
        if (std::any_of(exts.begin(), exts.end(), [&](const auto& ext) { return isLocal(ext) == local; })) groups += 24.f;
    extensionSettingsScroll_.contentSize = {extensionSettingsScroll_.frame.w,
                                            std::max(54.f, groups + 36.f * float(exts.size()) + 8.f)};

    extensionSettingsScroll_.content = [&](const ElementContext&, DrawList&, Rect content, ControlState) {
        float y = content.y;
        if (exts.empty()) {
            text("No extensions installed.", content.x + 10.f, y + 16.f, 12.f, FontWeight::Regular, tc.textSecondary);
            text("Click “Add Extensions” above.", content.x + 10.f, y + 32.f, 12.f, FontWeight::Regular, tc.textSecondary);
            return;
        }
        const Vec4 scrollClip{extensionSettingsScroll_.frame.x, extensionSettingsScroll_.frame.y,
                              extensionSettingsScroll_.frame.w, extensionSettingsScroll_.frame.h};
        for (bool local : {true, false}) {
            if (!std::any_of(exts.begin(), exts.end(), [&](const auto& ext) { return isLocal(ext) == local; })) continue;
            text(local ? "Your Extensions" : "Installed", content.x + 10.f, y + 13.f,
                 11.5f, FontWeight::Semibold, tc.textSecondary, 0, scrollClip);
            y += 24.f;
            for (const auto& ext : exts) {
                if (isLocal(ext) != local) continue;
                Rect row{content.x, y, content.w - 2.f, 34.f};
                y += 36.f;
                if (row.bottom() < extensionSettingsScroll_.frame.y || row.y > extensionSettingsScroll_.frame.bottom()) continue;
                extensionSettingsRows_.push_back({ext.id, row});
                const bool sel = ext.id == settingsSelectedExtID_;
                if (sel) rect(row, 8.5f, tc.accentBlue);
                else if (row.contains(ctx.mouse))
                    rect(row, 8.5f, ctx.darkMode ? Vec4::hex(0xffffff, .08f) : Vec4::hex(0, .05f));

                // Crisp animated checkbox (white-on-blue when row is selected)
                auto [itAnim, inserted] = settingsUI_.extCheckAnim.emplace(ext.id, ext.enabled ? 1.f : 0.f);
                const float tAnim = stepCheckboxAnim(itAnim->second, ext.enabled, 0.f, 0.14f, !prefersReducedMotion());
                CheckboxRadioConfig cbCfg;
                cbCfg.size = 15.f;
                cbCfg.checkboxRadius = 4.f;
                cbCfg.borderColor = Vec4::rgba(0.f, 0.f, 0.f, 0.f);
                if (sel) {
                    cbCfg.checkedColor = Vec4::hex(0xffffff);
                    cbCfg.glyphColor = tc.accentBlue;
                    cbCfg.uncheckedColor = Vec4::rgba(1.f, 1.f, 1.f, .18f);
                }
                ControlState cbState{};
                Rect cbHit{row.x + 4.f, row.y + 4.f, 26.f, row.h - 8.f};
                cbState.hovered = cbHit.contains(ctx.mouse);
                cbState.pressed = settingsUI_.extCheckPressedId == ext.id && cbState.hovered;
                drawCheckbox(ctx, out, tc, row.x + 8.f, row.y + (row.h - cbCfg.size) * .5f,
                             ext.enabled, "", scrollClip, &cbCfg, cbState, false, true, tAnim);

                Rect ico{row.x + 31.f, row.y + 6.5f, 21.f, 21.f};
                icon(ext, ico, 5.5f, ext.enabled ? 1.f : 0.45f, sel ? Vec4::hex(0xffffff) : tc.textSecondary);
                Rect label{ico.right() + 8.f, row.y, row.right() - ico.right() - 16.f, row.h};
                text(ext.name, label.x, label.center().y, 12.5f,
                     sel ? FontWeight::Medium : FontWeight::Regular,
                     sel ? Vec4::hex(0xffffff) : tc.textPrimary, 0, {label.x, label.y, label.w, label.h});
            }
        }
    };
    extensionSettingsScroll_.draw(ctx, out);
    extensionSettingsScroll_.content = {};

    if (selected == exts.end()) {
        settingsUI_.extDetails.reset();
        text("Select an extension to view details and permissions.",
             right.center().x, right.center().y, 13.f, FontWeight::Regular, tc.textSecondary, 1);
        return;
    }

    const auto& ext = *selected;
    const bool described = isDescribedExtension(ext);
    auto state = extensionDetailsFor(ext.id);
    state->rows.clear();
    auto width = [&](const std::string& value, float size, FontWeight weight = FontWeight::Regular) {
        return rendererRef_ ? rendererRef_->measureTextWidth(value, size, weight) : float(value.size()) * size * .55f;
    };
    auto wrap = [&](const std::string& value, float maxWidth, float size,
                    FontWeight weight = FontWeight::Regular, size_t limit = 0) {
        std::vector<std::string> lines;
        std::istringstream words(value);
        std::string line, word;
        while (words >> word) {
            if (!line.empty() && width(line + " " + word, size, weight) > maxWidth) {
                if (limit && lines.size() + 1 == limit) {
                    line += "…";
                    break;
                }
                lines.push_back(std::move(line));
                line.clear();
            }
            if (!line.empty()) line += " ";
            line += word;
        }
        if (!line.empty()) lines.push_back(std::move(line));
        return lines;
    };

    // Keep identity and actions pinned while the permissions and shortcut list scroll.
    const Rect artwork{right.x + 16, right.y + 15, 48, 48};
    if (described && !images_.contains("ext_ico:" + ext.id)) {
        rect(artwork, 11, Vec4::hex(0x008aff));
        icon(ext, artwork, 11, 1, Vec4::hex(0xffffff));
    } else {
        icon(ext, artwork, 11);
    }
    const float x = artwork.right() + 15;
    const float textW = right.right() - x - 16;
    float y = right.y + 23;
    auto headerLine = [&](const std::string& label, float size, FontWeight weight, Vec4 color, float indent = 0.f) {
        const float available = textW - indent;
        text(rendererRef_ ? rendererRef_->fitText(label, available, size, weight) : label,
             x + indent, y, size, weight, color, 0, {x + indent, y - 10, available, 20});
    };
    headerLine(ext.name, 14, FontWeight::Bold, tc.textPrimary);
    if (!described) {
        std::string metadata = ext.version;
        if (!ext.author.empty()) metadata += (metadata.empty() ? "from " : " from ") + ext.author;
        if (!metadata.empty()) {
            float indent = width(ext.name, 14, FontWeight::Bold) + 5;
            if (indent + width(metadata, 12) > textW) {
                indent = 0;
                y += 17;
            }
            headerLine(metadata, 12, FontWeight::Regular, tc.textSecondary, indent);
        }
    }
    y += 20;
    for (const auto& line : wrap(ext.description, textW, 13, FontWeight::Regular, 3)) {
        headerLine(line, 13, FontWeight::Regular, tc.textPrimary);
        y += 16;
    }
    if (described) {
        if (auto date = extensionCreationDate(ext.installedAt); !date.empty()) {
            y += 3;
            headerLine(date, 11.5f, FontWeight::Regular, tc.textSecondary);
            y += 16;
        }
    }
    const float btnY = std::max(artwork.bottom() - 12, y + 3);
    auto headerButton = [&](GlassButton& button, const std::string& label, float left, bool destructive = false) {
        if (destructive) configureDestructiveGlassCapsuleButton(button, label);
        else {
            configureGlassCapsuleButton(button, label);
            button.config.labelColor = tc.textPrimary;
        }
        button.frame = {left, btnY, extBtnWidth(rendererRef_, label, 54), 25};
        button.setEnabled(!profile_->pendingExtensionChanges.contains(ext.id));
        button.draw(ctx, out);
        return button.frame.right() + 8;
    };
    if (described) {
        const float next = headerButton(settingsUI_.extEditBtn, "Edit", x);
        headerButton(settingsUI_.extUninstallBtn, "Delete", next, true);
    } else {
        const float next = headerButton(settingsUI_.extUninstallBtn, "Uninstall", x);
        headerButton(settingsUI_.extClearStorageBtn, "Clear Storage…", next);
    }
    const float divider = btnY + 37;
    rect({right.x, divider, right.w, 1}, 0, tc.separator);
    const Rect body{right.x + 15, divider + 1, right.w - 30, std::max(1.f, right.bottom() - divider - 9)};
    extensionDetailScroll_.frame = body;
    extensionDetailScroll_.showsIndicators = true;

    const auto& profiles = profile_->profiles;
    std::vector<std::string> profileLines;
    std::vector<std::pair<size_t, std::string>> profileNames;
    if (profiles.isEnabled()) {
        std::vector<std::string> names;
        for (const auto& profile : profiles.profiles())
            if (ext.enabled && profiles.isExtensionEnabled(profile.id, ext.id)) names.push_back(profile.name);
        std::string summary = "“" + ext.name + "” is ";
        if (names.empty()) summary += "inactive in all profiles.";
        else {
            summary += "active in the ";
            for (size_t i = 0; i < names.size(); ++i) {
                if (i) summary += i + 1 == names.size() ? " and " : ", ";
                profileNames.emplace_back(summary.size(), names[i]);
                summary += names[i];
            }
            summary += names.size() == 1 ? " profile." : " profiles.";
        }
        profileLines = wrap(summary, body.w - 16, 12.5f);
    }
    const auto headline = wrap(ext.permissionHeadline, body.w - 76, 13, FontWeight::Bold);
    const auto details = wrap(ext.permissionDetail, body.w - 76, 12.5f);
    const float warningH = 34 + 16 * float(headline.size()) + 15 * float(details.size());
    const bool siteAccess = described || ext.hasBroadWebAccess;
    const auto hint = wrap(state->available && state->access.empty() ? "This extension does not offer website access controls."
                         : state->access == "ON_CLICK" ? "This extension can access a website when you click its toolbar button."
                         : state->access == "ON_SPECIFIC_SITES" ? "This extension can access selected websites."
                         : "You can change which websites this extension can access.", body.w, 12.5f);

    // Reserve a column even for commands with no suggested binding.
    std::vector<ExtensionShortcut> shortcuts = ext.shortcuts;
    if (described && shortcuts.empty()) shortcuts.push_back({ext.name, {}, "_execute_action"});
    float labelW = 0, keyW = 76;
    bool modified = false;
    for (const auto& [label, key, command] : shortcuts) {
        auto it = state->bindings.find(command);
        const auto display = formatShortcutDisplay(it == state->bindings.end() ? key : it->second);
        modified |= display != formatShortcutDisplay(key);
        keyW = std::max(keyW, std::ceil(width(display, 12, FontWeight::Medium)) + 20);
        labelW = std::max(labelW, width(label, 12.5f));
    }
    keyW = std::min(keyW, body.w * .4f);
    labelW = std::min(labelW, body.w - keyW - 56);

    // All offsets are relative to the top of the scrolling content.
    const float privateY = 23 + (profileLines.empty() ? 0 : 73 + 16 * float(profileLines.size()));
    const float permissionsY = privateY + 54;
    const float cardY = permissionsY + 22;
    const float hintY = cardY + warningH + 24;
    const float websitesY = hintY + 16 * float(hint.size());
    const float shortcutsY = siteAccess ? websitesY + 50 : hintY;
    const float rowsY = shortcutsY + 31;
    const float footerY = rowsY + 27 * float(shortcuts.size()) + 7;
    const float bottom = !shortcuts.empty() ? footerY + 24 : siteAccess ? websitesY + 24 : cardY + warningH;
    extensionDetailScroll_.contentSize = {body.w, bottom + 18};
    extensionDetailScroll_.content = [&](const ElementContext&, DrawList&, Rect content, ControlState) {
        const Vec4 clip{body.x, body.y, body.w, body.h};
        const float left = content.x, top = content.y;
        auto bodyText = [&](const std::string& value, float indent, float offset, Vec4 color,
                            FontWeight weight = FontWeight::Regular, float size = 12.5f) {
            text(value, left + indent, top + offset, size, weight, color, 0, clip);
        };
        auto bodyButton = [&](GlassButton& button, const std::string& label, float indent, float offset) {
            configureGlassCapsuleButton(button, label);
            button.frame = {left + indent, top + offset, extBtnWidth(rendererRef_, label), 24};
            button.draw(ctx, out, clip);
        };
        if (!profileLines.empty()) {
            bodyText("Profiles:", 0, 23, tc.textPrimary);
            float offset = 46;
            size_t start = 0;
            for (const auto& line : profileLines) {
                size_t last = 0;
                auto span = [&](size_t end, Vec4 color) {
                    if (end > last) bodyText(line.substr(last, end - last), 15 + width(line.substr(0, last), 12.5f), offset, color);
                    last = end;
                };
                for (const auto& [pos, name] : profileNames) {
                    if (pos >= start + line.size()) break;
                    if (pos + name.size() <= start) continue;
                    span(pos > start ? pos - start : 0, tc.textSecondary);
                    span(std::min(line.size(), pos + name.size() - start), tc.textPrimary);
                }
                span(line.size(), tc.textSecondary);
                start += line.size() + 1;
                offset += 16;
            }
            bodyButton(settingsUI_.extProfilesBtn, "Manage Profiles…", 15, offset + 5);
        }
        bodyText("Private Browsing:", 0, privateY, tc.textPrimary);
        auto& check = settingsUI_.extPrivateCheck;
        check.overlay = true;
        check.config.animate = !prefersReducedMotion();
        check.config.labelFontSize = 12.5f;
        check.label = "Allow in Private Browsing";
        check.frame = {left + 15, top + privateY + 11, body.w - 15, 22};
        check.setEnabled((ext.supportsPrivate || described) && !profile_->pendingExtensionChanges.contains(ext.id));
        check.setChecked(ext.allowInPrivate, false);
        check.draw(ctx, out, clip);

        bodyText("Permissions:", 0, permissionsY, tc.textPrimary);
        const Rect warning{left, top + cardY, body.w, warningH};
        const auto ink = ext.hasBroadWebAccess
            ? (ctx.darkMode ? Vec4::hex(0xffe5a0) : Vec4::hex(0x605324)) : tc.textPrimary;
        const auto fill = ext.hasBroadWebAccess
            ? (ctx.darkMode ? Vec4::hex(0x755716, .6f) : Vec4::hex(0xfbefb7, .95f))
            : (ctx.darkMode ? Vec4::hex(0xffffff, .07f) : Vec4::hex(0, .04f));
        out.uiOverlayRects.push_back(makeRectCmd(ctx, warning, 11, fill, {}, 0, {}, 0, 0, clip));
        text(ext.hasBroadWebAccess ? "sf:hand.raised.fill" : "sf:checkmark.shield.fill",
             left + 32, warning.center().y, 32, FontWeight::Regular, ink, 1, clip);
        float offset = cardY + 23;
        for (const auto& line : headline) {
            bodyText(line, 60, offset, ink, FontWeight::Bold, 13);
            offset += 16;
        }
        offset += 4;
        for (const auto& line : details) {
            bodyText(line, 60, offset, ext.hasBroadWebAccess ? ink : tc.textSecondary);
            offset += 15;
        }
        if (siteAccess) {
            offset = hintY;
            for (const auto& line : hint) {
                bodyText(line, 0, offset, tc.textPrimary);
                offset += 16;
            }
            settingsUI_.extWebsitesBtn.setEnabled(true);
            bodyButton(settingsUI_.extWebsitesBtn, "Edit Websites…", 0, websitesY);
        }
        if (shortcuts.empty()) return;
        bodyText("•", 3, shortcutsY, tc.textPrimary, FontWeight::Bold);
        bodyText("Shortcuts", 15, shortcutsY, tc.textPrimary, FontWeight::Bold);
        bodyText("Offers keyboard shortcuts:", 15, shortcutsY + 20, tc.textSecondary);
        offset = rowsY;
        for (const auto& [label, defaultKey, command] : shortcuts) {
            auto it = state->bindings.find(command);
            const auto& feedback = state->feedback[command];
            const float focus = feedback.focus.value();
            const auto key = formatShortcutDisplay(it == state->bindings.end() ? defaultKey : it->second);
            const Rect badge{left + 18 + labelW + 9, top + offset, keyW, 22};
            const Rect clear{badge.right() + 2, badge.y, 18, badge.h};
            state->rows.push_back({badge, clear, command, defaultKey});
            auto color = tc.textSecondary;
            if (key.empty() || state->pending) color.w *= .55f;
            else color.w += (1.f - color.w) * feedback.clear.value();
            const float size = state->pressed == command ? 10.5f : 12.f + feedback.clear.value();
            text("sf:xmark.circle.fill", clear.center().x, clear.center().y, size, FontWeight::Regular, color, 1, clip);
            auto border = tc.separator;
            border.w += .16f * feedback.hover.value();
            out.uiOverlayRects.push_back(makeRectCmd(ctx, badge, 6,
                ctx.darkMode ? Vec4::hex(0xffffff, .08f) : Vec4::hex(0xffffff, .42f),
                border, .75f, {}, 0, 0, clip));
            if (focus > 0) {
                auto ring = tc.accentBlue;
                ring.w *= .42f * focus;
                out.uiOverlayRects.push_back(makeRectCmd(ctx, badge.inset(-1.5f, -1.5f), 7.5f, {},
                    ring, 2.f, {}, 0, 0, clip));
            }
            const auto fieldText = [&](const std::string& value, float opacity, Vec4 ink) {
                if (value.empty() || opacity <= 0) return;
                ink.w *= opacity;
                const auto fitted = rendererRef_ ? rendererRef_->fitText(value, badge.w - 16, 12, FontWeight::Medium) : value;
                text(fitted, badge.x + 8, badge.center().y, 12, FontWeight::Medium, ink, 0,
                     {badge.x + 4, badge.y + 1, badge.w - 8, badge.h - 2});
            };
            fieldText(key, 1 - 2 * focus, tc.textPrimary);
            fieldText("Type…", 2 * focus - 1, tc.textSecondary);
            text(rendererRef_ ? rendererRef_->fitText(label, labelW + 1, 12.5f, FontWeight::Regular) : label,
                 left + 18, badge.center().y, 12.5f, FontWeight::Regular, tc.textPrimary, 0,
                 {left + 18, clip.y, labelW + 2, clip.w});
            offset += 27;
        }
        settingsUI_.extRestoreBtn.setEnabled(modified && !state->pending);
        bodyButton(settingsUI_.extRestoreBtn, "Restore Default Shortcuts", 15, footerY);
    };
    extensionDetailScroll_.draw(ctx, out);
    extensionDetailScroll_.content = {};
}
} // namespace safarium

namespace safarium {
void SafariumApp::openDescribedEditor(const InstalledExtension& ext) {
    auto path = fs::path(std::u8string(ext.path.begin(), ext.path.end()));
    auto draft = DescribedExtensionInstallation::read(path);
    if (!draft) return;
    if (auxiliaryWindow_ == AuxiliaryWindow::Settings && profile_->activeBrowserWindow &&
        profile_->activeBrowserWindow != this) {
        auto* browser = profile_->activeBrowserWindow;
        browser->activateWindow();
        browser->openDescribedDraft(*draft, ext.id, false);
        return;
    }
    openDescribedDraft(*draft, ext.id, false);
}

void SafariumApp::openDescribedDraft(DescribedExtensionDraft draft, std::string id, bool preview) {
    if (privateMode_ || describedInstallResult_ || describedEditorSaveResult_) return;
    describedEditorID_ = std::move(id);
    describedEditingPreview_ = preview;
    describedEditorOriginal_ = draft;
    describedEditorDraft_ = std::move(draft);
    describedEditorDeleting_ = false;
    describeError_.clear();
    describedChange_.setValue("");
    describedChange_.blur();
    describedChange_.overlay = true;
    describedChange_.config.wrap = true;
    describedChange_.config.cornerRadius = 18.f;
    describedChange_.config.useGlassSurface = false;
    describedChange_.config.fillColor = Vec4{};
    describedChange_.config.padX = 10.f;
    describedChange_.config.padY = 9.f;
    describedChange_.config.fontSize = 13.f;
    describedChange_.config.lineHeight = 18.f;
    describedChange_.config.borderWidth = 0.75f;
    describedChange_.config.focusBorderWidth = 1.5f;
    describedChange_.config.showFocusRing = true;
    describedChange_.placeholder = "Describe a change…";
    describedName_.setText(describedEditorDraft_->plan.name);
    describedName_.alignment = TextEditState::Alignment::Center;
    describedName_.centersPlaceholder = true;
    describedNameFocused_ = false;
    describedEditorScroll_.scrollTo({});
    describedSiteControls_.clear();
    describedSiteControls_.resize(describedEditorDraft_->plan.sites.size());
    for (size_t i = 0; i < describedSiteControls_.size(); ++i) {
        auto& popup = describedSiteControls_[i];
        configureSettingsPopup(popup);
        popup.config.fontSize = 13.f;
        popup.config.padX = 7.f;
        popup.hitTest = [this](Rect r, Vec2 p) {
            return describedEditorScroll_.frame.contains(p) && r.contains(p);
        };
        popup.drawBackground = [](const ElementContext&, DrawList&, Rect, ControlState) {};
        popup.drawIndicator = [](const ElementContext& c, DrawList& dl, Rect arrow, ControlState state) {
            auto center = arrow.center();
            const float opacity = state.pressed ? .16f : state.hovered ? .10f : .055f;
            dl.uiOverlayRects.push_back(makeRectCmd(c, {center.x-15, center.y-15, 30, 30}, 15,
                Vec4::hex(c.darkMode ? 0xffffff : 0, opacity)));
            putTextCmd(c, dl, "sf:chevron.up.chevron.down", center.x, center.y, 11, FontWeight::Semibold,
                       themeFor(c).textPrimary, 1, 2);
        };
        popup.addItem("Allow", 1);
        popup.addItem("Deny", 2);
        const auto site = describedEditorDraft_->plan.sites[i];
        popup.setValue(describedEditorDraft_->allowedSites.contains(site) ? 1 : 2);
        popup.onCommit = [this, site](int value) {
            if (!describedEditorDraft_) return;
            if (value == 1) describedEditorDraft_->allowedSites.insert(site);
            else describedEditorDraft_->allowedSites.erase(site);
        };
    }
    auto& remove = settingsUI_.describedDeleteBtn;
    configureGlassCapsuleButton(remove, "Delete", false, 28);
    remove.config.glass.variant = GlassVariant::Tinted;
    remove.config.glass.tintColor = Vec4::hex(0xff3b30, .22f);
    remove.drawOverlay = {};
    configureGlassCapsuleButton(settingsUI_.describedCancelBtn, "Cancel", false, 28);
    configureGlassCapsuleButton(settingsUI_.describedSaveBtn, "Done", true, 28);
    for (auto* button : {&remove, &settingsUI_.describedCancelBtn, &settingsUI_.describedSaveBtn}) {
        button->config.padX = 0;
        button->config.fontSize = 13;
        button->blur();
    }
    describedEditorSheet_.margin = 12.f;
    describedEditorSheet_.drawGlassBacking = false;
    describedEditorSheet_.dismissOnOutsideClick = false;
    describedEditorSheet_.open();
}

bool SafariumApp::describedEditorInput(const InputEvent& ev) {
    if (!describedEditorSheet_.isOpen() || !describedEditorDraft_) return false;
    continueSheetDrag(describedEditorSheet_, ev);
    auto trimStr = [](const std::string& s) -> std::string {
        auto first = s.find_first_not_of(" \r\n\t");
        if (first == std::string::npos) return {};
        return s.substr(first, s.find_last_not_of(" \r\n\t") - first + 1);
    };
    ElementContext ctx{};
    ctx.time = time_;
    ctx.vpW = vpW_;
    ctx.vpH = vpH_;
    ctx.mouse = mouse_;
    ctx.darkMode = darkMix_.value >= .5f;

    const bool busy = describedGeneration_ != nullptr || describedEditorSaveResult_ != nullptr;
    if (busy) {
        if (describedGeneration_) {
            settingsUI_.describedCancelBtn.config.onClick = [this] {
                if (describedGeneration_) describedGeneration_->cancel();
                describedGeneration_.reset();
                describedResult_.reset();
                describedChange_.blur();
                describedNameFocused_ = false;
                describedSiteControls_.clear();
                describedEditorSheet_.dismiss();
            };
            if (ev.type == InputEvent::KeyDown && ev.keyCode == KeyCode::Escape) {
                settingsUI_.describedCancelBtn.config.onClick();
                return true;
            }
            if (settingsUI_.describedCancelBtn.input(ev)) return true;
        }
        if (ev.type == InputEvent::MouseDown) describedEditorSheet_.input(ev);
        return true;
    }

    auto dismiss = [&] {
        describedEditorSheet_.dismiss();
        describedChange_.blur();
        describedNameFocused_ = false;
        describedSiteControls_.clear();
    };
    auto save = [&] {
        auto draft = *describedEditorDraft_;
        draft.plan.name = trimStr(describedName_.text);
        if (draft.plan.name.empty()) return;
        describeError_.clear();
        if (!draft.plan.validate(&describeError_)) return;
        const std::string changeText = trimStr(describedChange_.value());
        auto originalID = describedEditorID_;
        if (!changeText.empty()) {
            describedEditorDraft_ = std::move(draft);
            describedChange_.blur();
            describedNameFocused_ = false;
            beginDescribedGeneration(changeText, true);
            return;
        }
        if (describedEditingPreview_) {
            previewDescribed(std::move(draft), originalID.empty() ? std::nullopt : std::optional<std::string>(originalID));
            dismiss();
            return;
        }
        if (describedEditorOriginal_ && draft == *describedEditorOriginal_) {
            dismiss();
            return;
        }
        if (originalID.empty() || !profile_->pendingExtensionChanges.insert(originalID).second) return;
        describedEditorDeleting_ = false;
        describedEditorSaveResult_ = std::make_shared<AIGenerationResult>();
        auto result = describedEditorSaveResult_;
        auto registry = std::shared_ptr<ExtensionRegistryStore>(profile_, &profile_->extensions);
        auto profile = profile_;
        DescribedExtensionInstallation::install(std::move(draft), originalID, std::move(registry),
            [result, profile, originalID](bool ok, std::string value) {
                profile->pendingExtensionChanges.erase(originalID);
                if (ok) { ++profile->extensionsRevision; result->result = std::move(value); }
                else result->error = std::move(value);
                result->done = true;
            });
    };
    auto removeExt = [&] {
        const bool isInstalled = !describedEditorID_.empty() && !describedEditingPreview_;
        const std::string displayName = trimStr(describedName_.text).empty()
            ? describedEditorDraft_->plan.name
            : trimStr(describedName_.text);
        AlertOptions alert;
        alert.headline = "Delete “" + displayName + "”?";
        alert.informativeText = isInstalled
            ? ("The extension will be removed from " + settingsStore_.data().effectiveAppName() + ".")
            : "The draft will be discarded.";
        alert.actions = {{1, "Delete Extension", AlertActionRole::Destructive}, {2, "Cancel", AlertActionRole::Cancel}};
        extensionManagementAlert_.present(std::move(alert), [this, isInstalled](AlertResult choice) {
            if (choice.kind != AlertResultKind::Action || choice.actionID != 1) return;
            if (!describedEditorSheet_.isOpen() || !describedEditorDraft_) return;
            if (!isInstalled) {
                describedPreview_.reset();
                resizeWebTabs();
                describedEditorSheet_.dismiss();
                describedChange_.blur();
                describedNameFocused_ = false;
                describedSiteControls_.clear();
                return;
            }
            const auto id = describedEditorID_;
            if (id.empty() || !profile_->pendingExtensionChanges.insert(id).second) return;
            describeError_.clear();
            describedEditorDeleting_ = true;
            describedEditorSaveResult_ = std::make_shared<AIGenerationResult>();
            auto result = describedEditorSaveResult_;
            auto registry = std::shared_ptr<ExtensionRegistryStore>(profile_, &profile_->extensions);
            auto profile = profile_;
            const auto targetDraft = describedEditorOriginal_.value_or(*describedEditorDraft_);
            DescribedExtensionInstallation::remove(targetDraft, id, std::move(registry),
                [result, profile, id](bool ok, std::string value) {
                    profile->pendingExtensionChanges.erase(id);
                    if (ok) { ++profile->extensionsRevision; result->result = std::move(value); }
                    else result->error = value.empty() ? "The extension could not be deleted." : std::move(value);
                    result->done = true;
                });
        });
    };

    for (auto& popup : describedSiteControls_) if (popup.isOpen()) { popup.input(ev, ctx); return true; }
    if (ev.type == InputEvent::KeyDown) {
        if (ev.keyCode == KeyCode::Escape) { dismiss(); return true; }
        if ((ev.keyCode == KeyCode::Return || ev.keyCode == KeyCode::KeypadEnter) &&
            !(ev.shift && describedChange_.state().focused)) {
            save();
            return true;
        }
    }
    const auto point = Vec2{ev.x, ev.y};
    const bool insideBody = describedEditorScroll_.frame.contains(point);
    if (ev.type == InputEvent::MouseDown) {
        describedNameFocused_ = insideBody && describedNameRect_.contains(point);
        if (!insideBody) describedChange_.blur();
    }
    if ((insideBody || (ev.type != InputEvent::MouseDown && ev.type != InputEvent::Scroll)) &&
        describedChange_.input(ev, time_)) return true;
    for (auto& popup : describedSiteControls_) if (popup.input(ev, ctx)) return true;

    settingsUI_.describedCancelBtn.config.onClick = dismiss;
    settingsUI_.describedSaveBtn.config.onClick = save;
    settingsUI_.describedDeleteBtn.config.onClick = removeExt;
    if (settingsUI_.describedCancelBtn.input(ev)) return true;
    if (!trimStr(describedName_.text).empty() && settingsUI_.describedSaveBtn.input(ev)) return true;
    if (settingsUI_.describedDeleteBtn.input(ev)) return true;

    if (ev.type == InputEvent::KeyDown && describedNameFocused_) {
        describedName_.handleKey(ev, time_);
        return true;
    }
    if (describedEditorScroll_.input(ev)) return true;
    if (ev.type == InputEvent::MouseMove && describedName_.mouseSelecting) {
        describedName_.handleMouseDrag(ev.x, time_);
        return true;
    }
    if (ev.type == InputEvent::MouseUp || ev.type == InputEvent::FocusLost || ev.type == InputEvent::Cancel) {
        describedName_.handleMouseUp();
    }
    if (ev.type == InputEvent::MouseDown) {
        if (insideBody && describedNameRect_.contains(point)) {
            describedChange_.blur();
            describedNameFocused_ = true;
            describedName_.handleMouseDown(point.x, ev.clickCount, ev.shift, time_);
            return true;
        }
        describedNameFocused_ = false;
    }
    if (ev.type == InputEvent::MouseDown) describedEditorSheet_.input(ev);
    return true;
}

void SafariumApp::drawDescribedEditor(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc) {
    if (!describedEditorSheet_.isRendered()) {
        if (!describedEditorSheet_.isOpen() && describedEditorDraft_) {
            describedEditorDraft_.reset();
            describedEditorOriginal_.reset();
        }
        return;
    }
    if (!describedEditorDraft_) return;
    auto trimStr = [](const std::string& s) -> std::string {
        auto first = s.find_first_not_of(" \r\n\t");
        if (first == std::string::npos) return {};
        return s.substr(first, s.find_last_not_of(" \r\n\t") - first + 1);
    };
    const bool busy = describedGeneration_ != nullptr || describedEditorSaveResult_ != nullptr;
    const bool hasChange = !trimStr(describedChange_.value()).empty();
    const bool nameValid = !trimStr(describedName_.text).empty();
    // Size the scrollable body from the text and site list. The actions stay
    // outside the scroll view, even at the minimum browser window height.
    const float width = std::min(360.f, ctx.vpW - 2 * describedEditorSheet_.margin);
    const float column = std::max(1.f, width - 40.f);
    const auto& plan = describedEditorDraft_->plan;
    std::vector<std::string> lines;
    std::string summary = plan.summary;
    for (auto& ch : summary) if (ch == '\n' || ch == '\t' || ch == '\r') ch = ' ';
    while (!summary.empty()) {
        auto line = renderer.fitText(summary, column - 20, 13, FontWeight::Regular);
        if (line == summary) { lines.push_back(line); break; }
        if (line.ends_with("…")) line.resize(line.size() - std::string_view("…").size());
        if (line.empty()) break;
        auto end = summary.rfind(' ', line.size());
        if (!end || end == std::string::npos) end = line.size();
        lines.push_back(summary.substr(0, end));
        summary.erase(0, summary.find_first_not_of(' ', end));
    }
    const auto rows = describedChange_.value().empty() ? 1 : std::clamp<size_t>(describedChange_.lineCount(), 1, 5);
    const float changeH = 18.f * (1 + rows);
    const float changeY = 226.f + 16.f * lines.size();
    constexpr float rowHeight = 52.f, footerH = 69.f;
    const float accessY = changeY + changeH + 40.f;
    const float bodyHeight = accessY + rowHeight * plan.sites.size() + 20;
    const float statusH = (busy || !describeError_.empty()) ? 30.f : 0.f;
    describedEditorSheet_.size = {width, std::min(bodyHeight + footerH + statusH, 660.f)};
    describedEditorSheet_.content = [&](const ElementContext& c, DrawList& dl, Rect r, ControlState) {
        const auto lineColor = Vec4::hex(c.darkMode ? 0xffffff : 0, c.darkMode ? .14f : .10f);
        dl.uiOverlayRects.push_back(makeRectCmd(c, r, 26, Vec4::hex(c.darkMode ? 0x252527 : 0xffffff),
            lineColor, .5f, Vec4::rgba(0,0,0,c.darkMode ? .4f : .22f), 28, 10));
        const float footerDividerY = r.bottom() - footerH;
        const float footerBtnY = footerDividerY + 20.f;
        const float x = r.x + 20, w = r.w - 40;
        describedEditorScroll_.frame = {r.x, r.y + 8, r.w, std::max(0.f, r.h - footerH - statusH - 8)};
        describedEditorScroll_.contentSize = {r.w, bodyHeight - 8};
        describedEditorScroll_.content = [&](const ElementContext&, DrawList&, Rect body, ControlState) {
            const float top = body.y - 8;
            const Rect icon{r.center().x - 48, top + 32, 96, 96};
            auto image = images_.find("ext_ico:" + describedEditorID_);
            if (image != images_.end() && image->second) {
                ImageStyle style;
                style.layer = ImageLayer::Overlay;
                style.radius = 23;
                dl.drawImage(image->second, icon, style);
            } else {
                dl.uiOverlayRects.push_back(makeRectCmd(c, icon, 23, Vec4::hex(0x008aff)));
                putTextCmd(c, dl, "sf:puzzlepiece.extension.fill", icon.center().x, icon.center().y,
                           44, FontWeight::Medium, Vec4::hex(0xffffff), 1, 2);
            }
            describedNameRect_ = {x, icon.bottom() + 20, w, 46};
            TextFieldConfig field;
            field.useGlassSurface = false;
            field.fillColor = Vec4{};
            field.cornerRadius = 12;
            field.padX = 10;
            field.fontSize = 22;
            field.fontWeight = FontWeight::Semibold;
            field.showClearButton = false;
            field.borderWidth = 1;
            field.focusBorderWidth = 1.5f;
            field.borderColor = lineColor;
            field.focusBorderColor = tc.accentBlue;
            drawTextField(c, dl, renderer, tc, describedNameRect_, describedName_, "Extension name",
                          describedNameFocused_ && !busy, {}, -1, -1, -1, -1, 1, true, "", &field);
            float lineY = describedNameRect_.bottom() + 24;
            for (const auto& line : lines) {
                putTextCmd(c, dl, line, x + 10, lineY, 13, FontWeight::Regular, tc.textPrimary, 0, 2);
                lineY += 16;
            }
            describedChange_.frame = {x, top + changeY, w, changeH};
            describedChange_.config.placeholderColor = Vec4::hex(c.darkMode ? 0xababaf : 0x808080);
            describedChange_.config.borderColor = lineColor;
            describedChange_.config.focusBorderColor = tc.accentBlue;
            describedChange_.setEnabled(!busy);
            describedChange_.draw(c, dl, renderer);
            putTextCmd(c, dl, "Website Access", x + 10, top + accessY - 16, 13, FontWeight::Regular, tc.textPrimary, 0, 2);
            const Rect access{x, top + accessY, w, rowHeight * plan.sites.size()};
            dl.uiOverlayRects.push_back(makeRectCmd(c, access, 9,
                Vec4::hex(c.darkMode ? 0xffffff : 0, c.darkMode ? .045f : .012f),
                Vec4::hex(c.darkMode ? 0xffffff : 0, .045f), .75f));
            for (size_t i = 0; i < describedSiteControls_.size(); ++i) {
                auto& popup = describedSiteControls_[i];
                const float y = access.y + i * rowHeight;
                if (i) dl.uiOverlayRects.push_back(makeRectCmd(c, {x + 10, y, w - 20, 1}, 0,
                    Vec4::hex(c.darkMode ? 0xffffff : 0, .065f)));
                popup.frame = {access.right() - 88, y + 10, 78, 32};
                auto host = renderer.fitText(DescribedExtension::displayLabel(plan.sites[i]), w - 102, 13, FontWeight::Regular);
                putTextCmd(c, dl, host, x + 10, y + rowHeight / 2, 13, FontWeight::Regular, tc.textPrimary, 0, 2);
                if (!popup.isOpen()) popup.draw(c, dl, &renderer);
            }
        };
        describedEditorScroll_.draw(c, dl);
        describedEditorScroll_.content = {};
        if (busy) {
            const float sy = footerDividerY - 16.f;
            ProgressTrack spinner;
            spinner.style = ProgressTrack::Style::Spinning;
            spinner.indeterminate = true;
            spinner.animating = true;
            spinner.frame = {x, sy - 7.f, 14.f, 14.f};
            spinner.phase = std::fmod(time_, 1.f);
            spinner.drawFill = [&](const ElementContext&, DrawList&, Rect dot, ControlState) {
                dl.uiOverlayRects.push_back(makeRectCmd(c, dot, dot.w * .5f, tc.textSecondary));
            };
            spinner.draw(c, dl);
            const char* msg = describedGeneration_
                ? "Building your changes…"
                : (describedEditorDeleting_ ? "Deleting extension…" : "Updating extension…");
            putTextCmd(c, dl, msg, x + 22.f, sy, 12.5f, FontWeight::Regular, tc.textSecondary, 0, 2,
                       {x + 22.f, sy - 10.f, w - 22.f, 20.f});
        } else if (!describeError_.empty()) {
            putTextCmd(c, dl, describeError_, x, footerDividerY - 16.f, 11.5f, FontWeight::Regular,
                       Vec4::hex(0xff3b30), 0, 2, {x, footerDividerY - 28.f, w, 24.f});
        }

        dl.uiOverlayRects.push_back(makeRectCmd(c, {r.x, footerDividerY, r.w, 1}, 0, lineColor));
        dl.beginOverlayGroup(DrawList::OverlayLayer::Panel);
        describedDeleteRect_ = {x, footerBtnY, 70, 28};
        const float saveWidth = hasChange ? 116.f : 70.f;
        describedSaveRect_ = {r.right() - 20 - saveWidth, footerBtnY, saveWidth, 28};
        describedCancelRect_ = {describedSaveRect_.x - 78, footerBtnY, 70, 28};

        settingsUI_.describedDeleteBtn.frame = describedDeleteRect_;
        settingsUI_.describedDeleteBtn.config.labelColor = c.darkMode ? Vec4::hex(0xff6961) : Vec4::hex(0xff3b30);
        settingsUI_.describedDeleteBtn.setEnabled(!busy);
        settingsUI_.describedCancelBtn.frame = describedCancelRect_;
        settingsUI_.describedCancelBtn.setEnabled(!busy || describedGeneration_ != nullptr);
        const bool saveEmph = !busy && nameValid;
        settingsUI_.describedSaveBtn.config.label = hasChange ? "Build Changes" : "Done";
        settingsUI_.describedSaveBtn.frame = describedSaveRect_;
        settingsUI_.describedSaveBtn.setEnabled(saveEmph);
        settingsUI_.describedDeleteBtn.draw(c, dl);
        settingsUI_.describedCancelBtn.draw(c, dl);
        settingsUI_.describedSaveBtn.draw(c, dl);
    };
    describedEditorSheet_.draw(ctx, out);
    describedEditorSheet_.content = {};
    for (auto& popup : describedSiteControls_) if (popup.isOpen()) popup.draw(ctx, out, &renderer);
}
} // namespace safarium
