#include "safarium_app.hpp"
#include "local_extension_install.hpp"
#include "described_extension_installation.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>

namespace safarium {
using namespace lg;
namespace fs = std::filesystem;
namespace {
bool isLocal(const InstalledExtension& ext) {
    const auto name = fs::path(std::u8string(ext.path.begin(), ext.path.end())).filename().string();
    return !name.starts_with("crx-") && !name.starts_with("cws-");
}

std::string formatShortcutDisplay(const std::string& raw) {
#ifdef __APPLE__
    std::string mods, key;
    size_t start = 0;
    while (start < raw.size()) {
        size_t plus = raw.find('+', start);
        std::string part = raw.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        while (!part.empty() && std::isspace(static_cast<unsigned char>(part.front()))) part.erase(part.begin());
        while (!part.empty() && std::isspace(static_cast<unsigned char>(part.back()))) part.pop_back();
        std::string low = part;
        for (char& c : low) c = char(std::tolower(static_cast<unsigned char>(c)));
        if (low == "ctrl" || low == "control" || low == "macctrl") mods += "⌃";
        else if (low == "alt" || low == "option") mods += "⌥";
        else if (low == "shift") mods += "⇧";
        else if (low == "command" || low == "cmd") mods += "⌘";
        else {
            key = part;
            for (char& c : key) c = char(std::toupper(static_cast<unsigned char>(c)));
        }
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    return mods.empty() && key.empty() ? raw : (mods + key);
#else
    return raw;
#endif
}

float extBtnWidth(Renderer* renderer, const std::string& label, float minW = 72.f) {
    if (!renderer) return std::max(minW, float(label.size()) * 7.5f + 24.f);
    return std::ceil(std::max(minW, renderer->measureTextWidth(label, 13.f, FontWeight::Regular) + 26.f));
}
} // namespace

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
    const std::string action = clearStorage ? "Clear Storage" : "Uninstall";
    const auto question = action + (clearStorage ? " for “" : " “") + ext.name + "”?";
    const std::string detail = clearStorage
        ? "All locally stored preferences, cached data, and IndexedDB storage for this extension will be removed."
        : ("This will remove the extension and its local files from " + settingsStore_.data().effectiveAppName() + ".");
    AlertOptions options;
    options.headline = question;
    options.informativeText = detail;
    options.actions = {{1, action, AlertActionRole::Destructive}, {2, "Cancel", AlertActionRole::Cancel}};
    extensionManagementAlert_.present(std::move(options), [profile = profile_, ext, clearStorage](AlertResult result) {
        if (result.kind != AlertResultKind::Action || result.actionID != 1 ||
            !profile->pendingExtensionChanges.insert(ext.id).second) return;
        auto done = [profile, id = ext.id](bool ok, std::string error) {
            profile->pendingExtensionChanges.erase(id);
            ++profile->extensionsRevision;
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
        settingsUI_.extUninstallBtn.config.onClick = [this, ext] { confirmExtensionAction(ext, false); };
        settingsUI_.extClearStorageBtn.config.onClick = [this, ext] { confirmExtensionAction(ext, true); };
        settingsUI_.extEditBtn.config.onClick = [this, ext] { openDescribedEditor(ext); };
        if (settingsUI_.extUninstallBtn.frame.w > 0 && settingsUI_.extUninstallBtn.input(ev)) return true;
        if (settingsUI_.extClearStorageBtn.frame.w > 0 && settingsUI_.extClearStorageBtn.input(ev)) return true;
        if (settingsUI_.extEditBtn.frame.w > 0 &&
            (ev.type != InputEvent::MouseDown || extensionDetailScroll_.frame.contains(point)) &&
            settingsUI_.extEditBtn.input(ev)) return true;
        settingsUI_.extPrivateCheck.onChange = [this, ext](bool allowed) {
            if (!ext.supportsPrivate) return;
            if (!profile_->pendingExtensionChanges.insert(ext.id).second) return;
            WebEngine::shared().setExtensionPrivateAccess(ext.id, allowed,
                [profile = profile_, id = ext.id, allowed](bool ok, std::string error) {
                    if (ok && profile->extensions.setAllowInPrivate(id, allowed)) ++profile->extensionsRevision;
                    else if (ok) WebEngine::shared().setExtensionPrivateAccess(id, !allowed, {});
                    else profile->extensionManagementError = std::move(error);
                    profile->pendingExtensionChanges.erase(id);
                });
        };
        if (settingsUI_.extPrivateCheck.frame.w > 0 &&
            (ev.type != InputEvent::MouseDown || extensionDetailScroll_.frame.contains(point)) &&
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
    extensionUninstallRect_ = extensionClearStorageRect_ = extensionPrivateRect_ = extensionEditRect_ = {};
    settingsUI_.extUninstallBtn.frame = {};
    settingsUI_.extClearStorageBtn.frame = {};
    settingsUI_.extEditBtn.frame = {};
    settingsUI_.extPrivateCheck.frame = {};
    extensionDetailScroll_.frame = {};

    const auto& exts = extensionStore_.extensions();
    auto selected = std::find_if(exts.begin(), exts.end(),
                                 [&](const auto& ext) { return ext.id == settingsSelectedExtID_; });
    if (selected == exts.end()) {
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
                if (sel) {
                    cbCfg.checkedColor = Vec4::hex(0xffffff);
                    cbCfg.glyphColor = tc.accentBlue;
                    cbCfg.uncheckedColor = Vec4::rgba(1.f, 1.f, 1.f, .18f);
                    cbCfg.borderColor = Vec4::rgba(1.f, 1.f, 1.f, .65f);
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
        text("Select an extension to view details and permissions.",
             right.center().x, right.center().y, 13.f, FontWeight::Regular, tc.textSecondary, 1);
        return;
    }

    const auto& ext = *selected;
    Rect artwork{right.x + 18.f, right.y + 16.f, 46.f, 46.f};
    icon(ext, artwork, 11.f);
    const float contentX = artwork.right() + 14.f;
    const float endX = right.right() - 16.f;
    const float textW = std::max(80.f, endX - contentX);

    // Inline Title + Version/Author (exact Swift lines 1883-1897)
    const float nameW = rendererRef_ ? rendererRef_->measureTextWidth(ext.name, 14.f, FontWeight::Bold)
                                     : float(ext.name.size()) * 8.f;
    text(ext.name, contentX, right.y + 23.f, 14.f, FontWeight::Bold, tc.textPrimary, 0,
         {contentX, right.y + 10.f, textW, 26.f});
    std::string version = ext.version + (ext.author.empty() ? "" : " from " + ext.author);
    if (contentX + nameW + 8.f < endX - 24.f) {
        text(version, contentX + nameW + 8.f, right.y + 23.5f, 12.5f, FontWeight::Regular, tc.textSecondary, 0,
             {contentX + nameW + 8.f, right.y + 10.f, endX - (contentX + nameW + 8.f), 26.f});
    }

    auto wrap = [&](std::string value, float maxWidth, float size, FontWeight weight) {
        std::vector<std::string> lines;
        while (!value.empty()) {
            size_t n = value.size();
            while (rendererRef_ && n > 1 && rendererRef_->measureTextWidth(value.substr(0, n), size, weight) > maxWidth) {
                auto space = value.rfind(' ', n - 1);
                if (space == std::string::npos || !space) break;
                n = space;
            }
            lines.push_back(value.substr(0, n));
            value.erase(0, std::min(value.size(), n + (n < value.size() && value[n] == ' ' ? 1u : 0u)));
        }
        return lines;
    };

    std::string desc = ext.description.empty() ? "Installed browser extension." : ext.description;
    auto descLines = wrap(desc, textW, 12.5f, FontWeight::Regular);
    if (descLines.size() > 3) descLines.resize(3);
    float y = right.y + 42.f;
    for (const auto& line : descLines) {
        text(line, contentX, y, 12.5f, FontWeight::Regular, tc.textPrimary, 0, {contentX, y - 9.f, textW, 18.f});
        y += 16.f;
    }

    // Native macOS 27 .glass capsule buttons aligned with title/description (exact Swift lines 1909-2031)
    const float btnY = std::max(artwork.bottom() - 20.f, y + 6.f);
    const float uninstallW = extBtnWidth(rendererRef_, "Uninstall", 82.f);
    const float clearW = extBtnWidth(rendererRef_, "Clear Storage…", 122.f);
    extensionUninstallRect_ = {contentX, btnY, uninstallW, 24.f};
    extensionClearStorageRect_ = {extensionUninstallRect_.right() + 10.f, btnY, clearW, 24.f};

    configureGlassCapsuleButton(settingsUI_.extUninstallBtn, "Uninstall");
    settingsUI_.extUninstallBtn.frame = extensionUninstallRect_;
    settingsUI_.extUninstallBtn.draw(ctx, out);

    configureGlassCapsuleButton(settingsUI_.extClearStorageBtn, "Clear Storage…");
    settingsUI_.extClearStorageBtn.frame = extensionClearStorageRect_;
    settingsUI_.extClearStorageBtn.draw(ctx, out);

    const float divY = extensionUninstallRect_.bottom() + 14.f;
    rect({right.x + 12.f, divY, right.w - 24.f, 1.f}, 0.f, tc.separator);

    extensionDetailScroll_.frame = {right.x + 18.f, divY + 1.f, right.w - 36.f,
                                    std::max(1.f, right.bottom() - 8.f - (divY + 1.f))};
    extensionDetailScroll_.showsIndicators = true;

    const bool described = fs::is_regular_file(
        fs::path(std::u8string(ext.path.begin(), ext.path.end())) / DescribedExtensionDraft::metadataFilename);
    auto headline = wrap(ext.permissionHeadline, std::max(120.f, extensionDetailScroll_.frame.w - 74.f),
                         12.5f, FontWeight::Semibold);
    auto details = wrap(ext.permissionDetail, std::max(120.f, extensionDetailScroll_.frame.w - 74.f),
                        12.f, FontWeight::Regular);
    const float warningH = 28.f + 15.f * float(headline.size() + details.size());

    std::vector<std::pair<std::string, std::string>> shortcuts;
    Json manifest;
    if (Json::loadFile(ext.path + "/manifest.json", manifest)) {
        for (const auto& [command, def] : manifest.get("commands").oval) {
            auto label = def.get("description").asString("");
            if (label.empty()) {
                label = (command == "_execute_action" || command == "_execute_browser_action")
                    ? "Open extension popup" : command;
            }
            const auto& key = def.get("suggested_key");
#ifdef _WIN32
            auto shortcut = key.get("windows").asString();
#elif defined(__APPLE__)
            auto shortcut = key.get("mac").asString();
#else
            auto shortcut = key.get("linux").asString();
#endif
            if (shortcut.empty()) shortcut = key.get("default").asString(key.asString());
            if (!shortcut.empty()) shortcuts.push_back({std::move(label), formatShortcutDisplay(shortcut)});
        }
    }

    extensionDetailScroll_.contentSize = {extensionDetailScroll_.frame.w,
                                          106.f + (described ? 34.f : 0.f) + warningH +
                                          (shortcuts.empty() ? 0.f : 56.f + 28.f * float(shortcuts.size()))};

    extensionDetailScroll_.content = [&](const ElementContext&, DrawList&, Rect content, ControlState) {
        const Vec4 detailClip{extensionDetailScroll_.frame.x, extensionDetailScroll_.frame.y,
                              extensionDetailScroll_.frame.w, extensionDetailScroll_.frame.h};
        float cursor = content.y + 14.f;
        text("Private Browsing:", content.x, cursor, 12.5f, FontWeight::Regular, tc.textPrimary, 0, detailClip);
        extensionPrivateRect_ = {content.x + 16.f, cursor + 12.f, content.w - 16.f, 22.f};
        settingsUI_.extPrivateCheck.overlay = true;
        settingsUI_.extPrivateCheck.config.animate = !prefersReducedMotion();
        settingsUI_.extPrivateCheck.config.labelFontSize = 12.5f;
        settingsUI_.extPrivateCheck.label = "Allow in Private Browsing";
        settingsUI_.extPrivateCheck.frame = extensionPrivateRect_;
        settingsUI_.extPrivateCheck.setEnabled(ext.supportsPrivate && !described);
        settingsUI_.extPrivateCheck.setChecked(ext.allowInPrivate, false);
        settingsUI_.extPrivateCheck.draw(ctx, out, detailClip);

        cursor += 52.f;
        text("Permissions:", content.x, cursor, 12.5f, FontWeight::Regular, tc.textPrimary, 0, detailClip);
        cursor += 16.f;
        if (described) {
            const float editW = extBtnWidth(rendererRef_, "Edit Extension…", 126.f);
            extensionEditRect_ = {content.x, cursor, editW, 24.f};
            configureGlassCapsuleButton(settingsUI_.extEditBtn, "Edit Extension…");
            settingsUI_.extEditBtn.frame = extensionEditRect_;
            settingsUI_.extEditBtn.draw(ctx, out, detailClip);
            cursor += 34.f;
        }
        Rect warning{content.x, cursor, content.w - 2.f, warningH};
        auto ink = ext.hasBroadWebAccess
            ? (ctx.darkMode ? Vec4::rgba(.98f, .89f, .62f, 1.f) : Vec4::rgba(.345f, .275f, .067f, 1.f))
            : tc.textPrimary;
        auto detailInk = ext.hasBroadWebAccess ? ink : tc.textSecondary;
        if (ext.hasBroadWebAccess) detailInk.w *= ctx.darkMode ? .84f : .90f;
        Vec4 fill = ext.hasBroadWebAccess
            ? (ctx.darkMode ? Vec4::rgba(.36f, .28f, .08f, .55f) : Vec4::rgba(.992f, .945f, .776f, .92f))
            : (ctx.darkMode ? Vec4::hex(0xffffff, .07f) : Vec4::hex(0, .04f));
        Vec4 border = ext.hasBroadWebAccess
            ? (ctx.darkMode ? Vec4::rgba(.96f, .80f, .36f, .25f) : Vec4::rgba(.82f, .68f, .24f, .35f))
            : tc.separator;
        out.uiOverlayRects.push_back(makeRectCmd(ctx, warning, 11.f, fill, border, .5f, {}, 0, 0, detailClip));
        text(ext.hasBroadWebAccess ? "sf:hand.raised.fill" : "sf:checkmark.shield.fill",
             warning.x + 29.f, warning.center().y, 24.f, FontWeight::Regular,
             ext.hasBroadWebAccess ? ink : tc.textSecondary, 1, detailClip);
        float lineY = warning.y + 18.f;
        for (const auto& line : headline) {
            text(line, warning.x + 56.f, lineY, 12.5f, FontWeight::Semibold, ink, 0, detailClip);
            lineY += 15.f;
        }
        lineY += 4.f;
        for (const auto& line : details) {
            text(line, warning.x + 56.f, lineY, 12.f, FontWeight::Regular, detailInk, 0, detailClip);
            lineY += 15.f;
        }
        cursor = warning.bottom() + 20.f;
        if (!shortcuts.empty()) {
            text("Shortcuts", content.x, cursor, 12.5f, FontWeight::Semibold, tc.textPrimary, 0, detailClip);
            text("Offers keyboard shortcuts:", content.x, cursor + 18.f, 12.f, FontWeight::Regular,
                 tc.textSecondary, 0, detailClip);
            cursor += 34.f;
            for (const auto& [label, key] : shortcuts) {
                float w = std::max(56.f, rendererRef_ ? rendererRef_->measureTextWidth(key, 12.f, FontWeight::Medium) + 16.f : 56.f);
                Rect badge{content.right() - w - 2.f, cursor, w, 22.f};
                out.uiOverlayRects.push_back(makeRectCmd(ctx, badge, 6.f,
                    ctx.darkMode ? Vec4::hex(0xffffff, .08f) : Vec4::hex(0, .045f),
                    ctx.darkMode ? Vec4::hex(0xffffff, .14f) : Vec4::hex(0, .10f), .5f, {}, 0, 0, detailClip));
                text(key, badge.center().x, badge.center().y, 12.f, FontWeight::Medium, tc.textPrimary, 1, detailClip);
                text(label, content.x, badge.center().y, 12.5f, FontWeight::Regular, tc.textPrimary, 0,
                     {content.x, cursor, badge.x - content.x - 12.f, 22.f});
                cursor += 28.f;
            }
        }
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
    if (privateMode_) return;
    describedEditorID_ = std::move(id);
    describedEditingPreview_ = preview;
    describedEditorDraft_ = std::move(draft);
    describeError_.clear();
    describedChange_.setValue("");
    describedChange_.overlay = true;
    describedChange_.config.cornerRadius = 18.f;
    describedChange_.config.useGlassSurface = true;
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
    configureGlassCapsuleButton(settingsUI_.describedDeleteBtn, "Delete", false, 28.f);
    settingsUI_.describedDeleteBtn.config.glass.tintColor = Vec4::hex(0xff3b30, .14f);
    settingsUI_.describedDeleteBtn.config.labelColor = Vec4::hex(0xff3b30);
    settingsUI_.describedDeleteBtn.blur();
    configureGlassCapsuleButton(settingsUI_.describedCancelBtn, "Cancel", false, 28.f);
    settingsUI_.describedCancelBtn.blur();
    configureGlassCapsuleButton(settingsUI_.describedSaveBtn, "Done", true, 28.f);
    settingsUI_.describedSaveBtn.blur();
    describedEditorSheet_.size = {410.f, 475.f};
    describedEditorSheet_.open();
}

bool SafariumApp::describedEditorInput(const InputEvent& ev) {
    if (!describedEditorSheet_.isOpen() || !describedEditorDraft_) return false;
    ElementContext ctx{};
    ctx.time = time_;
    ctx.vpW = vpW_;
    ctx.vpH = vpH_;
    ctx.mouse = mouse_;
    ctx.darkMode = darkMix_.value >= .5f;

    if (describedGeneration_) {
        settingsUI_.describedCancelBtn.config.onClick = [this] {
            if (describedGeneration_) describedGeneration_->cancel();
            describedGeneration_.reset();
            describedResult_.reset();
            describedEditorSheet_.dismiss();
        };
        if (ev.type == InputEvent::KeyDown && ev.keyCode == KeyCode::Escape) {
            settingsUI_.describedCancelBtn.config.onClick();
            return true;
        }
        settingsUI_.describedCancelBtn.input(ev);
        return true;
    }

    if (describedChange_.input(ev, time_)) return true;
    for (auto& popup : describedSiteControls_) if (popup.isOpen()) { popup.input(ev, ctx); return true; }
    for (auto& popup : describedSiteControls_) if (popup.input(ev, ctx)) return true;

    auto dismiss = [&] {
        describedEditorSheet_.dismiss();
        describedSiteControls_.clear();
    };
    auto save = [&] {
        auto draft = *describedEditorDraft_;
        draft.plan.name = describedName_.text;
        auto first = draft.plan.name.find_first_not_of(" \r\n\t");
        auto last = draft.plan.name.find_last_not_of(" \r\n\t");
        if (first == std::string::npos) return;
        draft.plan.name = draft.plan.name.substr(first, last - first + 1);
        auto originalID = describedEditorID_;
        if (!describedChange_.value().empty()) {
            describedEditorDraft_ = std::move(draft);
            beginDescribedGeneration(describedChange_.value(), true);
            return;
        }
        if (describedEditingPreview_) {
            previewDescribed(std::move(draft), originalID.empty() ? std::nullopt : std::optional<std::string>(originalID));
            dismiss();
            return;
        }
        if (!profile_->pendingExtensionChanges.insert(originalID).second) return;
        auto registry = std::shared_ptr<ExtensionRegistryStore>(profile_, &profile_->extensions);
        auto profile = profile_;
        DescribedExtensionInstallation::install(std::move(draft), originalID, std::move(registry),
            [profile, originalID](bool ok, std::string error) {
                profile->pendingExtensionChanges.erase(originalID);
                if (ok) ++profile->extensionsRevision;
                else profile->extensionManagementError = std::move(error);
            });
        dismiss();
    };
    auto removeExt = [&] {
        if (describedEditingPreview_) {
            describedPreview_.reset();
            resizeWebTabs();
            dismiss();
            return;
        }
        const auto id = describedEditorID_;
        const auto& extensions = extensionStore_.extensions();
        auto item = std::find_if(extensions.begin(), extensions.end(), [&](const auto& ext) { return ext.id == id; });
        if (item != extensions.end()) confirmExtensionAction(*item, false);
        dismiss();
    };

    settingsUI_.describedCancelBtn.config.onClick = dismiss;
    settingsUI_.describedSaveBtn.config.onClick = save;
    settingsUI_.describedDeleteBtn.config.onClick = removeExt;
    if (settingsUI_.describedCancelBtn.input(ev)) return true;
    if (settingsUI_.describedSaveBtn.input(ev)) return true;
    if (settingsUI_.describedDeleteBtn.input(ev)) return true;

    if (describedEditorScroll_.input(ev)) return true;

    const auto point = Vec2{ev.x, ev.y};
    if (ev.type == InputEvent::KeyDown) {
        if (ev.keyCode == KeyCode::Escape) { dismiss(); return true; }
        if (ev.keyCode == KeyCode::Return || ev.keyCode == KeyCode::KeypadEnter) { save(); return true; }
        if (describedNameFocused_) { describedName_.handleKey(ev, time_); return true; }
    }
    if (ev.type == InputEvent::MouseMove && describedName_.mouseSelecting) {
        describedName_.handleMouseDrag(ev.x, time_);
        return true;
    }
    if (ev.type == InputEvent::MouseUp || ev.type == InputEvent::FocusLost || ev.type == InputEvent::Cancel) {
        describedName_.handleMouseUp();
    }
    if (ev.type == InputEvent::MouseDown) {
        if (describedNameRect_.contains(point)) {
            describedNameFocused_ = true;
            describedName_.handleMouseDown(point.x, ev.clickCount, ev.shift, time_);
            return true;
        }
        describedNameFocused_ = false;
    }
    return describedEditorSheet_.input(ev);
}

void SafariumApp::drawDescribedEditor(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc) {
    if (!describedEditorSheet_.isRendered()) {
        if (!describedEditorSheet_.isOpen() && describedEditorDraft_) describedEditorDraft_.reset();
        return;
    }
    if (!describedEditorDraft_) return;
    describedEditorSheet_.content = [&](const ElementContext& c, DrawList& dl, Rect r, ControlState) {
        float x = r.x + 24.f, w = r.w - 48.f;
        const Rect icon{r.center().x - 38.f, r.y + 24.f, 76.f, 76.f};
        dl.uiOverlayRects.push_back(makeRectCmd(c, icon, 19.f, Vec4::hex(0x5856d6)));
        putTextCmd(c, dl, "sf:puzzlepiece.extension.fill", icon.center().x, icon.center().y,
                   35.f, FontWeight::Medium, Vec4::hex(0xffffff), 1, 2);
        describedNameRect_ = {x, icon.bottom() + 16.f, w, 42.f};
        TextFieldConfig field;
        field.useGlassSurface = true;
        field.cornerRadius = 18.f;
        field.padX = 14.f;
        field.fontSize = 20.f;
        field.fontWeight = FontWeight::Semibold;
        field.showClearButton = false;
        field.borderWidth = .75f;
        field.focusBorderWidth = 1.5f;
        field.borderColor = c.darkMode ? Vec4::hex(0xffffff, .12f) : Vec4::hex(0, .12f);
        field.focusBorderColor = Vec4::rgba(tc.accentBlue.x, tc.accentBlue.y, tc.accentBlue.z, .68f);
        drawTextField(glassPress_.field(c, describedNameRect_), dl, renderer, tc, describedNameRect_, describedName_, "Extension name", describedNameFocused_, {},
                      -1, 12, -1, -1, 1, true, "", &field);
        auto summary = describedEditorDraft_->plan.summary;
        float y = describedNameRect_.bottom() + 16.f;
        while (!summary.empty() && y < r.y + 236.f) {
            size_t n = summary.size();
            while (renderer.measureTextWidth(summary.substr(0, n), 13.f, FontWeight::Regular) > w) {
                auto space = summary.rfind(' ', n - 1);
                if (space == std::string::npos || !space) break;
                n = space;
            }
            putTextCmd(c, dl, summary.substr(0, n), x, y, 13.f, FontWeight::Regular, tc.textSecondary, 0, 2);
            summary.erase(0, std::min(summary.size(), n + (n < summary.size() && summary[n] == ' ' ? 1u : 0u)));
            y += 17.f;
        }
        y += 6.f;
        describedChange_.frame = {x, y, w, 38.f};
        describedChange_.draw(c, dl, renderer);
        y += 53.f;
        putTextCmd(c, dl, "Website Access", x, y, 14.f, FontWeight::Semibold, tc.textPrimary, 0, 2);
        const float accessHeight = 24.f + std::max(24.f, 33.f * float(describedSiteControls_.size()) - 9.f);
        const Rect access{x, y + 13.f, w, std::min(accessHeight, std::max(1.f, r.bottom() - 66.f - y - 13.f))};
        dl.uiOverlayRects.push_back(makeRectCmd(c, access, 10.f, c.darkMode ? Vec4::hex(0xffffff, .05f) : Vec4::hex(0, .05f)));
        describedEditorScroll_.frame = access.inset(12.f, 12.f);
        describedEditorScroll_.showsIndicators = true;
        describedEditorScroll_.contentSize = {describedEditorScroll_.frame.w,
                                              std::max(24.f, 33.f * float(describedSiteControls_.size()) - 9.f)};
        describedEditorScroll_.content = [&](const ElementContext&, DrawList&, Rect body, ControlState) {
            for (size_t i = 0; i < describedSiteControls_.size(); ++i) {
                auto& popup = describedSiteControls_[i];
                const float pw = settingsPopupContentWidth(popup, &renderer, 72.f, std::max(72.f, body.w * 0.45f));
                popup.frame = {body.right() - pw, body.y + float(i) * 33.f, pw, 24.f};
                const Rect label{body.x, popup.frame.y, std::max(0.f, body.w - pw - 12.f), 24.f};
                putTextCmd(c, dl, DescribedExtension::displayLabel(describedEditorDraft_->plan.sites[i]),
                           label.x, label.center().y, 13.f, FontWeight::Regular, tc.textPrimary, 0, 2,
                           {label.x, label.y, label.w, label.h});
                if (!popup.isOpen()) popup.draw(c, dl, &renderer);
            }
        };
        describedEditorScroll_.draw(c, dl);
        describedEditorScroll_.content = {};
        if (!describeError_.empty())
            putTextCmd(c, dl, describeError_, x, r.bottom() - 64.f, 11.5f, FontWeight::Regular,
                       Vec4::hex(0xff3b30), 0, 2, {x, r.bottom() - 78.f, w, 24.f});

        const float footer = r.bottom() - 43.f;
        dl.uiOverlayRects.push_back(makeRectCmd(c, {r.x, footer - 16.f, r.w, 1.f}, 0.f, tc.separator));
        describedDeleteRect_ = {r.x + 16.f, footer, 74.f, 28.f};
        const float saveWidth = describedChange_.value().empty() ? 72.f : 120.f;
        describedSaveRect_ = {r.right() - 16.f - saveWidth, footer, saveWidth, 28.f};
        describedCancelRect_ = {describedSaveRect_.x - 84.f, footer, 74.f, 28.f};

        settingsUI_.describedDeleteBtn.frame = describedDeleteRect_;
        settingsUI_.describedCancelBtn.frame = describedCancelRect_;
        settingsUI_.describedSaveBtn.frame = describedSaveRect_;
        settingsUI_.describedSaveBtn.config.label = describedGeneration_
            ? "Building…"
            : (describedChange_.value().empty() ? "Done" : "Build Changes");
        settingsUI_.describedDeleteBtn.draw(c, dl);
        settingsUI_.describedCancelBtn.draw(c, dl);
        settingsUI_.describedSaveBtn.draw(c, dl);
    };
    describedEditorSheet_.draw(ctx, out);
    describedEditorSheet_.content = {};
    for (auto& popup : describedSiteControls_) if (popup.isOpen()) popup.draw(ctx, out, &renderer);
}
} // namespace safarium
