#include "profiles_settings.hpp"
#include "sheet_actions.hpp"
#include <algorithm>
#include <cmath>
#include <set>

namespace safarium {
using namespace lg;

namespace {
std::vector<std::string> wrapProfileLines(Renderer& renderer, const std::string& text, float maxW,
                                          float size, FontWeight weight) {
    std::vector<std::string> lines;
    std::string rem = text;
    while (!rem.empty()) {
        size_t n = rem.size();
        while (n > 1 && renderer.measureTextWidth(rem.substr(0, n), size, weight) > maxW) {
            const auto space = rem.rfind(' ', n - 1);
            if (space != std::string::npos && space != 0) {
                n = space;
                continue;
            }
            // A profile name may have no spaces. Wrap it at a UTF-8
            // boundary so the confirmation still shows the complete name.
            size_t end = n - 1;
            while (end && (rem[end] & 0xc0) == 0x80) --end;
            if (!end) break;
            n = end;
        }
        lines.push_back(rem.substr(0, n));
        rem.erase(0, std::min(rem.size(), n + (n < rem.size() && rem[n] == ' ' ? 1u : 0u)));
    }
    return lines;
}

float measureBtnW(Renderer& renderer, const std::string& label, float minW = 92.f) {
    return std::ceil(std::max(minW, renderer.measureTextWidth(label, 13.f, FontWeight::Medium) + 28.f));
}

std::string trimProfileInput(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}
} // namespace

void ProfilesSettingsPane::reset(ProfileStore& store, const BookmarksStore& bookmarks) {
    close();
    configureGlassCapsuleButton(startBtn_, "Start Using Profiles", false, 28.f);
    startBtn_.config.fontWeight = FontWeight::Medium;
    configureGlassCapsuleButton(createCancelBtn_, "Cancel", false, 28.f);
    createCancelBtn_.config.fontWeight = FontWeight::Medium;
    configureGlassCapsuleButton(createConfirmBtn_, "Create Profile", true, 28.f);
    createConfirmBtn_.config.fontWeight = FontWeight::Medium;
    if (store.isEnabled()) {
        if (!store.find(selectedId_)) {
            selectedId_ = store.defaultProfileId();
            if (!store.find(selectedId_) && !store.profiles().empty())
                selectedId_ = store.profiles().front().id;
        }
        syncSelectedFields(store, bookmarks);
    }
    loaded_ = true;
}

void ProfilesSettingsPane::close() {
    loaded_ = false;
    nameFocused_ = false;
    pressedControl_ = 0;
    colorPopoverOpen_ = false;
    symbolPopoverOpen_ = false;
    closeCreateModal();
    closeDeleteModal();
    detailTabSpring_.snap(float(detailTab_));
    segLiftSpring_.snap(0.f);
    segDragging_ = false;
    detailContentAnim_ = 1.f;
    selectedRowYSnapped_ = false;
    colorPopoverAnim_.snap(0.f);
    symbolPopoverAnim_.snap(0.f);
    nameFocusAnim_ = 0.f;
    createNameFocusAnim_ = 0.f;
    favoritesPopup_.close();
    newWinPopup_.close();
    newTabPopup_.close();
    favoritesPopup_.onCommit = {};
    newWinPopup_.onCommit = {};
    newTabPopup_.onCommit = {};
    startBtn_.blur();
    extChecks_.clear();
}

void ProfilesSettingsPane::openCreateModal(const BookmarksStore& bookmarks) {
    createModalOpen_ = true;
    createSheet_.size = {434.f, 276.f};
    createSheet_.dismissOnEscape = true;
    createSheet_.dismissOnOutsideClick = true;
    createSheet_.interactiveMotion = true;
    createSheet_.style.shadowAlpha = .14f;
    createSheet_.onDismiss = [this] {
        createModalOpen_ = false;
        createNameFocused_ = false;
        colorPopoverOpen_ = false;
        symbolPopoverOpen_ = false;
        createExistingFolderPopup_.close();
        createExistingFolderPopup_.onCommit = {};
        createCancelBtn_.blur();
        createConfirmBtn_.blur();
    };
    createSheet_.open();
    colorPopoverOpen_ = false;
    symbolPopoverOpen_ = false;
    nameFocused_ = false;
    createNameEdit_.setText("");
    createNameFocused_ = true;
    createSymbol_ = "sf:person.crop.artframe";
    createColorHex_ = 0x95B0B6;
    createNewFolder_ = true;

    createExistingFolderPopup_.close();
    createExistingFolderPopup_.contextMenu.items.clear();
    configureSettingsPopup(createExistingFolderPopup_);
    createFolderOptions_.clear();
    createFolderOptions_.push_back("");
    createExistingFolderPopup_.addItem("Favorites", 1);
    std::set<std::string> folders;
    for (const auto& b : bookmarks.all()) {
        if (!b.folder.empty() && b.folder != "Favorites" && b.folder != "Reading List")
            folders.insert(b.folder);
    }
    for (const auto& f : folders) {
        createFolderOptions_.push_back(f);
        createExistingFolderPopup_.addItem(f, int(createFolderOptions_.size()));
    }
    createExistingFolderPopup_.setValue(1);
    createCancelBtn_.blur();
    createConfirmBtn_.blur();
}

void ProfilesSettingsPane::closeCreateModal() {
    createModalOpen_ = false;
    createNameFocused_ = false;
    colorPopoverOpen_ = false;
    symbolPopoverOpen_ = false;
    createExistingFolderPopup_.close();
    createExistingFolderPopup_.onCommit = {};
    createCancelBtn_.blur();
    createConfirmBtn_.blur();
    createSheet_.dismiss();
}

void ProfilesSettingsPane::commitCreateModal(ProfileStore& store, const BookmarksStore& bookmarks) {
    const std::string name = trimProfileInput(createNameEdit_.text);
    if (name.empty()) return;
    std::string favFolder;
    if (createNewFolder_) {
        favFolder = name;
    } else {
        const int val = createExistingFolderPopup_.value();
        if (val >= 1 && val <= int(createFolderOptions_.size()))
            favFolder = createFolderOptions_[val - 1];
    }
    const std::string newId = store.createProfile(name, createSymbol_, createColorHex_, favFolder);
    if (newId.empty()) return;
    selectedId_ = newId;
    detailTab_ = 0;
    closeCreateModal();
    syncSelectedFields(store, bookmarks);
    if (onProfilesChanged) onProfilesChanged();
    if (onLayoutChanged) onLayoutChanged();
}

void ProfilesSettingsPane::openDeleteModal(const std::string& id, const std::string& name, bool lastCustom) {
    if (deleteModalOpen_) return;
    deleteTargetId_ = id;
    deleteTargetName_ = name;
    deleteTargetLastCustom_ = lastCustom;
    deletePressedBtn_ = 0;
    deleteModalOpen_ = true;
    colorPopoverOpen_ = false;
    symbolPopoverOpen_ = false;
    deleteSheet_.size = {256.f, lastCustom ? 218.f : 202.f};
    deleteSheet_.margin = 16.f;
    deleteSheet_.verticalAlignment = 0.50f;
    deleteSheet_.dismissOnEscape = true;
    deleteSheet_.dismissOnOutsideClick = false;
    deleteSheet_.interactiveMotion = true;
    deleteSheet_.onDismiss = [this] {
        deleteModalOpen_ = false;
        deletePressedBtn_ = 0;
    };
    deleteSheet_.open();
}

void ProfilesSettingsPane::closeDeleteModal() {
    deleteModalOpen_ = false;
    deletePressedBtn_ = 0;
    deleteSheet_.dismiss();
}

void ProfilesSettingsPane::tick(float dt, bool reducedMotion) {
    extScroll_.tick(dt);
    startBtn_.tick(dt, reducedMotion);
    createCancelBtn_.tick(dt, reducedMotion);
    createConfirmBtn_.tick(dt, reducedMotion);
    createSheet_.tick(dt, reducedMotion);
    deleteSheet_.tick(dt, reducedMotion);
    for (auto& [id, cb] : extChecks_) {
        cb.config.animate = !reducedMotion;
        cb.tick(dt);
    }
    detailTabSpring_.target = segDragging_ ? segDragPos_ : float(detailTab_);
    segLiftSpring_.target = segDragging_ ? 1.f : 0.f;
    colorPopoverAnim_.target = colorPopoverOpen_ ? 1.f : 0.f;
    symbolPopoverAnim_.target = symbolPopoverOpen_ ? 1.f : 0.f;
    if (reducedMotion) {
        detailTabSpring_.snap(detailTabSpring_.target);
        segLiftSpring_.snap(segLiftSpring_.target);
        selectedRowYSpring_.snap(selectedRowYSpring_.target);
        colorPopoverAnim_.snap(colorPopoverAnim_.target);
        symbolPopoverAnim_.snap(symbolPopoverAnim_.target);
        nameFocusAnim_ = nameFocused_ ? 1.f : 0.f;
        createNameFocusAnim_ = (createModalOpen_ && createNameFocused_) ? 1.f : 0.f;
        detailContentAnim_ = 1.f;
    } else if (dt > 0.f) {
        const float clampedDt = std::min(dt, 0.05f);
        detailTabSpring_.step(clampedDt);
        segLiftSpring_.step(clampedDt);
        if (selectedRowYSnapped_) selectedRowYSpring_.step(clampedDt);
        colorPopoverAnim_.step(clampedDt);
        symbolPopoverAnim_.step(clampedDt);
        auto stepFocus = [&](float& v, bool focused) {
            const float goal = focused ? 1.f : 0.f;
            const float dur = focused ? 0.18f : 0.14f;
            if (v < goal) v = std::min(goal, v + clampedDt / dur);
            else if (v > goal) v = std::max(goal, v - clampedDt / dur);
        };
        stepFocus(nameFocusAnim_, nameFocused_);
        stepFocus(createNameFocusAnim_, createModalOpen_ && createNameFocused_);
        if (detailContentAnim_ < 1.f) {
            detailContentAnim_ = std::min(1.f, detailContentAnim_ + clampedDt / 0.18f);
        }
    }
}

bool ProfilesSettingsPane::isAnimating() const {
    if (startBtn_.needsAnimation() || createCancelBtn_.needsAnimation() || createConfirmBtn_.needsAnimation())
        return true;
    const float nameGoal = nameFocused_ ? 1.f : 0.f;
    const float createNameGoal = (createModalOpen_ && createNameFocused_) ? 1.f : 0.f;
    if (detailTabSpring_.moving() || segLiftSpring_.moving() || (selectedRowYSnapped_ && selectedRowYSpring_.moving()) ||
        colorPopoverAnim_.moving() || symbolPopoverAnim_.moving() || createSheet_.animating() || deleteSheet_.animating() ||
        std::fabs(nameFocusAnim_ - nameGoal) > 0.001f ||
        std::fabs(createNameFocusAnim_ - createNameGoal) > 0.001f ||
        detailContentAnim_ < 0.999f)
        return true;
    for (const auto& [id, cb] : extChecks_) {
        if (cb.isAnimating()) return true;
    }
    return false;
}

float ProfilesSettingsPane::preferredContentHeight(const ProfileStore& store) const {
    if (!store.isEnabled()) return 346.f;
    return 446.f;
}

void ProfilesSettingsPane::syncSelectedFields(ProfileStore& store, const BookmarksStore& bookmarks) {
    const auto* prof = store.activeOrDefault(selectedId_);
    if (!prof) return;
    selectedId_ = prof->id;
    nameEdit_.setText(prof->name);
    nameFocused_ = false;

    favoritesPopup_.close();
    favoritesPopup_.contextMenu.items.clear();
    configureSettingsPopup(favoritesPopup_);
    folderOptions_.clear();
    folderOptions_.push_back("");
    favoritesPopup_.addItem("Favorites", 1);

    std::set<std::string> folders;
    for (const auto& b : bookmarks.all()) {
        if (!b.folder.empty() && b.folder != "Favorites" && b.folder != "Reading List")
            folders.insert(b.folder);
    }
    if (!prof->favoritesFolder.empty() && prof->favoritesFolder != "Favorites" && prof->favoritesFolder != "Reading List")
        folders.insert(prof->favoritesFolder);
    int selectedFavIdx = 1;
    for (const auto& f : folders) {
        folderOptions_.push_back(f);
        const int idx = int(folderOptions_.size());
        favoritesPopup_.addItem(f, idx);
        if (f == prof->favoritesFolder) selectedFavIdx = idx;
    }
    if (!prof->isPersonal() && prof->name != "Reading List" && prof->name != "Favorites" && !folders.contains(prof->name)) {
        folderOptions_.push_back(prof->name);
        favoritesPopup_.addItem("Create \"" + prof->name + "\"", int(folderOptions_.size()));
    }
    favoritesPopup_.setValue(selectedFavIdx);

    newWinPopup_.close();
    newWinPopup_.contextMenu.items.clear();
    configureSettingsPopup(newWinPopup_);
    newWinPopup_.addItem("Start Page", 1);
    newWinPopup_.addItem("Homepage", 2);
    newWinPopup_.addItem("Empty Page", 3);
    newWinPopup_.addItem("Same Page", 4);
    newWinPopup_.setValue(std::clamp(prof->newWindowOpensWith, 0, 3) + 1);

    newTabPopup_.close();
    newTabPopup_.contextMenu.items.clear();
    configureSettingsPopup(newTabPopup_);
    newTabPopup_.addItem("Start Page", 1);
    newTabPopup_.addItem("Homepage", 2);
    newTabPopup_.addItem("Empty Page", 3);
    newTabPopup_.addItem("Same Page", 4);
    newTabPopup_.setValue(std::clamp(prof->newTabOpensWith, 0, 3) + 1);
}

void ProfilesSettingsPane::commitName(ProfileStore& store) {
    const auto* cur = store.find(selectedId_);
    if (!cur) return;
    const std::string trimmed = trimProfileInput(nameEdit_.text);
    if (trimmed.empty()) {
        nameEdit_.setText(cur->name);
        return;
    }
    if (trimmed != cur->name) {
        BrowserProfileConfig upd = *cur;
        upd.name = trimmed;
        if (store.updateProfile(upd) && onProfilesChanged) onProfilesChanged();
    }
}

void ProfilesSettingsPane::completeDeleteProfile(const std::string& delId, ProfileStore& store, BookmarksStore& bookmarks) {
    if (onDeleteProfile ? onDeleteProfile(delId) : store.deleteProfile(delId)) {
        selectedId_ = store.defaultProfileId();
        selectedRowYSnapped_ = false;
        syncSelectedFields(store, bookmarks);
        if (onProfilesChanged) onProfilesChanged();
        if (onLayoutChanged) onLayoutChanged();
    }
}

bool ProfilesSettingsPane::input(const InputEvent& ev, const ElementContext& ctx, Rect pane,
                                 ProfileStore& store, BookmarksStore& bookmarks,
                                 const ExtensionRegistryStore& extensions) {
    (void)pane;
    if (!loaded_) reset(store, bookmarks);
    pmPress_.input(ev);
    using E = InputEvent;
    const Vec2 pt{ev.x, ev.y};

    // 1. Open Color / Symbol popovers intercept clicks first (in both modal and detail pane)
    if (colorPopoverOpen_) {
        if (ev.type == E::KeyDown && ev.keyCode == KeyCode::Escape) { colorPopoverOpen_ = false; return true; }
        if (ev.type == E::MouseDown) {
            for (const auto& [hex, r] : popoverColorRects_) {
                if (r.contains(pt)) {
                    if (createModalOpen_) {
                        createColorHex_ = hex;
                    } else if (const auto* cur = store.find(selectedId_)) {
                        BrowserProfileConfig upd = *cur;
                        upd.colorHex = hex;
                        if (store.updateProfile(upd) && onProfilesChanged) onProfilesChanged();
                    }
                    colorPopoverOpen_ = false;
                    return true;
                }
            }
            if (!colorPopoverRect_.contains(pt)) {
                colorPopoverOpen_ = false;
                return colorButtonRect_.contains(pt);
            }
            return true;
        }
        return ev.type == E::MouseUp || ev.type == E::MouseMove;
    }
    if (symbolPopoverOpen_) {
        if (ev.type == E::KeyDown && ev.keyCode == KeyCode::Escape) { symbolPopoverOpen_ = false; return true; }
        if (ev.type == E::MouseDown) {
            for (const auto& [sym, r] : popoverSymbolRects_) {
                if (r.contains(pt)) {
                    if (createModalOpen_) {
                        createSymbol_ = sym;
                    } else if (const auto* cur = store.find(selectedId_)) {
                        BrowserProfileConfig upd = *cur;
                        upd.symbol = sym;
                        if (store.updateProfile(upd) && onProfilesChanged) onProfilesChanged();
                    }
                    symbolPopoverOpen_ = false;
                    return true;
                }
            }
            if (!symbolPopoverRect_.contains(pt)) {
                symbolPopoverOpen_ = false;
                return symbolMoreRect_.contains(pt);
            }
            return true;
        }
        return ev.type == E::MouseUp || ev.type == E::MouseMove;
    }

    // 1b. Delete Profile confirmation modal sheet intercepts all input while open.
    // Route non-button background drags directly to lg::ModalSheet for native elastic drag & rebound.
    if (deleteModalOpen_) {
        deleteSheet_.onInput = [&](const InputEvent& e) -> bool {
            const Vec2 p{e.x, e.y};
            if (e.type == E::FocusLost || e.type == E::Cancel) {
                deletePressedBtn_ = 0;
                return false;
            }
            if (e.type == E::KeyDown) {
                if (e.keyCode == KeyCode::Escape) return false; // ModalSheet handles dismissOnEscape
                return true;
            }
            if (e.type == E::MouseDown) {
                if (deleteConfirmRect_.contains(p)) { deletePressedBtn_ = 1; return true; }
                if (deleteCancelRect_.contains(p)) { deletePressedBtn_ = 2; return true; }
                deletePressedBtn_ = 0;
                return false; // Let ModalSheet capture elastic background drag
            }
            if (e.type == E::MouseMove) return deletePressedBtn_ != 0;
            if (e.type == E::MouseUp) {
                if (deletePressedBtn_ == 0) return false;
                const int hit = std::exchange(deletePressedBtn_, 0);
                if (hit == 1 && deleteConfirmRect_.contains(p)) {
                    const std::string delId = deleteTargetId_;
                    closeDeleteModal();
                    completeDeleteProfile(delId, store, bookmarks);
                } else if (hit == 2 && deleteCancelRect_.contains(p)) {
                    closeDeleteModal();
                }
                return true;
            }
            return false;
        };
        return deleteSheet_.input(ev);
    }

    // 2. Create Profile modal sheet intercepts all input while open.
    // Route empty background drags to lg::ModalSheet for native elastic drag & rebound.
    if (createModalOpen_) {
        if (createExistingFolderPopup_.isOpen()) {
            createExistingFolderPopup_.input(ev, ctx);
            return true;
        }
        createSheet_.onInput = [&](const InputEvent& e) -> bool {
            const Vec2 p{e.x, e.y};
            if (e.type == E::FocusLost || e.type == E::Cancel) {
                createNameEdit_.handleMouseUp();
                return false;
            }
            if (e.type == E::KeyDown) {
                if (e.keyCode == KeyCode::Escape) return false; // ModalSheet handles dismissOnEscape
                if (e.keyCode == KeyCode::Return || e.keyCode == KeyCode::KeypadEnter) {
                    commitCreateModal(store, bookmarks);
                    return true;
                }
                if (createNameFocused_) {
                    createNameEdit_.handleKey(e, ctx.time);
                    return true;
                }
                return true;
            }
            if (e.type == E::MouseMove && createNameFocused_ && createNameEdit_.mouseSelecting) {
                createNameEdit_.handleMouseDrag(e.x, ctx.time);
                return true;
            }
            if (e.type == E::MouseUp && createNameEdit_.mouseSelecting) {
                createNameEdit_.handleMouseUp();
                return true;
            }
            createCancelBtn_.config.onClick = [this] { closeCreateModal(); };
            createConfirmBtn_.config.onClick = [this, &store, &bookmarks] { commitCreateModal(store, bookmarks); };
            const bool canCreate = !trimProfileInput(createNameEdit_.text).empty();
            createConfirmBtn_.setEnabled(canCreate);
            if (createCancelBtn_.frame.w > 0 && createCancelBtn_.input(e)) return true;
            if (canCreate && createConfirmBtn_.frame.w > 0 && createConfirmBtn_.input(e)) return true;
            if (!createNewFolder_ && createExistingFolderPopup_.frame.w > 0 && createExistingFolderPopup_.input(e, ctx))
                return true;

            if (e.type == E::MouseDown) {
                if (createNameRect_.contains(p)) {
                    createNameFocused_ = true;
                    createNameEdit_.handleMouseDown(e.x, e.clickCount, e.shift, ctx.time);
                    return true;
                }
                createNameFocused_ = false;
                for (const auto& [sym, r] : quickSymbolRects_) {
                    if (r.contains(p)) { createSymbol_ = sym; return true; }
                }
                if (symbolMoreRect_.contains(p)) { symbolPopoverOpen_ = true; colorPopoverOpen_ = false; return true; }
                if (colorButtonRect_.contains(p)) { colorPopoverOpen_ = true; symbolPopoverOpen_ = false; return true; }
                if (createRadioNewRect_.contains(p)) { createNewFolder_ = true; return true; }
                if (createRadioExistingRect_.contains(p)) { createNewFolder_ = false; return true; }
                return false; // Let ModalSheet handle outside-click dismiss or elastic background drag
            }
            return false;
        };
        return createSheet_.input(ev);
    }

    // 3. Onboarding empty state
    if (!store.isEnabled()) {
        startBtn_.config.onClick = [this, &bookmarks] { openCreateModal(bookmarks); };
        return startBtn_.frame.w > 0 && startBtn_.input(ev);
    }

    // 4. Active split-pane popups intercept first
    for (auto* popup : {&favoritesPopup_, &newWinPopup_, &newTabPopup_}) {
        if (popup->isOpen()) {
            popup->input(ev, ctx);
            return true;
        }
    }

    if (ev.type == E::Cancel || ev.type == E::FocusLost) {
        pressedControl_ = 0;
        if (nameFocused_) {
            commitName(store);
            nameFocused_ = false;
        }
        return false;
    }

    if (nameFocused_) {
        if (ev.type == E::KeyDown) {
            if (ev.keyCode == KeyCode::Return || ev.keyCode == KeyCode::KeypadEnter || ev.keyCode == KeyCode::Escape) {
                commitName(store);
                nameFocused_ = false;
                return true;
            }
            nameEdit_.handleKey(ev, ctx.time);
            return true;
        }
        if (ev.type == E::MouseMove && nameEdit_.mouseSelecting) {
            nameEdit_.handleMouseDrag(ev.x, ctx.time);
            return true;
        }
        if (ev.type == E::MouseUp && nameEdit_.mouseSelecting) {
            nameEdit_.handleMouseUp();
            return true;
        }
    }

    if (detailTab_ == 0) {
        for (auto* popup : {&favoritesPopup_, &newWinPopup_, &newTabPopup_}) {
            if (popup->frame.w > 0 && popup->input(ev, ctx)) return true;
        }
    } else {
        if (ev.type == E::Scroll && extScroll_.frame.contains(pt)) {
            if (extScroll_.input(ev)) return true;
        }
        for (const auto& ext : extensions.extensions()) {
            auto it = extChecks_.find(ext.id);
            if (it != extChecks_.end() && it->second.frame.w > 0) {
                const std::string extId = ext.id;
                it->second.onChange = [this, &store, extId](bool checked) {
                    if (store.setExtensionEnabled(selectedId_, extId, checked) && onProfilesChanged)
                        onProfilesChanged();
                };
                if (it->second.input(ev)) return true;
            }
        }
    }

    if (segDragging_) {
        const float segSpan = std::max(1.f, tabExtensionsRect_.center().x - tabGeneralRect_.center().x);
        const float norm = clampf((pt.x - tabGeneralRect_.center().x) / segSpan, 0.f, 1.f);
        if (ev.type == E::MouseMove) {
            segDragPos_ = norm;
            detailTabSpring_.target = norm;
            return true;
        }
        if (ev.type == E::MouseUp || ev.type == E::Cancel || ev.type == E::FocusLost) {
            segDragging_ = false;
            pressedControl_ = 0;
            const int nextTab = norm >= 0.5f ? 1 : 0;
            if (detailTab_ != nextTab) {
                detailContentDir_ = nextTab > detailTab_ ? 1 : -1;
                detailTab_ = nextTab;
                detailContentAnim_ = 0.f;
            }
            detailTabSpring_.target = float(detailTab_);
            segLiftSpring_.target = 0.f;
            return true;
        }
        return true;
    }

    if (ev.type == E::MouseUp && pressedControl_ != 0) {
        int kind = std::exchange(pressedControl_, 0);
        if (kind == 1 && addBtnRect_.contains(pt)) {
            openCreateModal(bookmarks);
            return true;
        }
        if (kind == 2 && removeBtnRect_.contains(pt)) {
            const auto* cur = store.find(selectedId_);
            if (cur && !cur->isPersonal()) {
                openDeleteModal(cur->id, cur->name, store.profiles().size() <= 2);
            }
            return true;
        }
        return true;
    }

    if (ev.type != E::MouseDown) return false;

    for (const auto& [id, row] : profileRowRects_) {
        if (row.contains(pt)) {
            if (nameFocused_) { commitName(store); nameFocused_ = false; }
            if (selectedId_ != id) {
                selectedId_ = id;
                syncSelectedFields(store, bookmarks);
            }
            return true;
        }
    }
    if (addBtnRect_.contains(pt)) { pressedControl_ = 1; return true; }
    if (removeBtnRect_.contains(pt)) { pressedControl_ = 2; return true; }
    if (segBarRect_.contains(pt)) {
        segDragging_ = true;
        const float segSpan = std::max(1.f, tabExtensionsRect_.center().x - tabGeneralRect_.center().x);
        segDragPos_ = clampf((pt.x - tabGeneralRect_.center().x) / segSpan, 0.f, 1.f);
        detailTabSpring_.target = segDragPos_;
        segLiftSpring_.target = 1.f;
        pressedControl_ = segDragPos_ < 0.5f ? 3 : 4;
        return true;
    }

    if (detailTab_ == 0) {
        if (nameFieldRect_.contains(pt)) {
            nameFocused_ = true;
            nameEdit_.handleMouseDown(ev.x, ev.clickCount, ev.shift, ctx.time);
            return true;
        }
        if (nameFocused_) {
            commitName(store);
            nameFocused_ = false;
        }
        for (const auto& [sym, r] : quickSymbolRects_) {
            if (r.contains(pt)) {
                if (const auto* cur = store.find(selectedId_)) {
                    BrowserProfileConfig upd = *cur;
                    upd.symbol = sym;
                    if (store.updateProfile(upd) && onProfilesChanged) onProfilesChanged();
                }
                return true;
            }
        }
        if (symbolMoreRect_.contains(pt)) {
            symbolPopoverOpen_ = true;
            colorPopoverOpen_ = false;
            return true;
        }
        if (colorButtonRect_.contains(pt)) {
            colorPopoverOpen_ = true;
            symbolPopoverOpen_ = false;
            return true;
        }
    }
    return false;
}

void ProfilesSettingsPane::drawColorPill(const ElementContext& c, DrawList& out, Rect r, uint32_t hex, bool selected) const {
    const Vec4 outerBorder = selected ? themeFor(c).accentBlue
                                      : (c.darkMode ? Vec4::rgba(1, 1, 1, .20f) : Vec4::rgba(0, 0, 0, .14f));
    out.uiOverlayRects.push_back(makeRectCmd(c, r, r.h * 0.5f,
        c.darkMode ? Vec4::rgba(1, 1, 1, .10f) : Vec4::rgba(0, 0, 0, .06f), outerBorder, selected ? 2.f : 0.75f));
    Rect inner = r.inset(3.f);
    if (hex == 0) {
        // Default neutral split circle/pill cleanly clipped at the vertical midline
        out.uiOverlayRects.push_back(makeRectCmd(c, inner, inner.h * 0.5f, Vec4::hex(0xf2f2f4),
            Vec4::rgba(0, 0, 0, .20f), 0.75f));
        Vec4 leftClip{inner.x, inner.y, inner.w * 0.5f, inner.h};
        out.uiOverlayRects.push_back(makeRectCmd(c, inner, inner.h * 0.5f, Vec4::hex(0x3a3a3c), {}, 0.f, {}, 0, 0, leftClip));
    } else {
        out.uiOverlayRects.push_back(makeRectCmd(c, inner, inner.h * 0.5f, Vec4::hex(hex),
            Vec4::rgba(0, 0, 0, .16f), 0.75f));
    }
}

void ProfilesSettingsPane::drawColorPopover(const ElementContext& c, DrawList& out, Rect anchor, Rect bounds, uint32_t selectedHex, float anim) {
    const float a = clampf(anim, 0.f, 1.f);
    if (a <= 0.01f) return;
    popoverColorRects_.clear();
    const auto& colors = ProfileStore::colorPalette();
    const float sw = 28.f, gap = 12.f, pad = 16.f;
    const float popW = pad * 2.f + 4.f * sw + 3.f * gap;
    const float popH = pad * 2.f + 4.f * sw + 3.f * gap;
    float px = std::clamp(anchor.center().x - popW * 0.5f, bounds.x + 12.f, std::max(bounds.x + 12.f, bounds.right() - popW - 12.f));
    float py = anchor.bottom() + 12.f;
    bool above = false;
    if (py + popH > bounds.bottom() - 8.f) {
        py = std::max(bounds.y + 8.f, anchor.y - popH - 12.f);
        above = true;
    }
    const Rect box{std::floor(px), std::floor(py), popW, popH};
    colorPopoverRect_ = box;
    const Vec2 beak{anchor.center().x, above ? (anchor.y - 2.f) : (anchor.bottom() + 2.f)};

    DrawList::ScopedOverlayGroup popScope(out, DrawList::OverlayLayer::Menu);
    const auto xf = drawToolbarPopover(c, out, box, beak, a);
    const ScopedPopoverTransform content(out, xf, box);

    for (size_t i = 0; i < colors.size() && i < 16; ++i) {
        const int col = int(i % 4), row = int(i / 4);
        Rect sr{box.x + pad + float(col) * (sw + gap),
                box.y + pad + float(row) * (sw + gap), sw, sw};
        if (colorPopoverOpen_) popoverColorRects_.push_back({colors[i].hex, sr});
        const bool sel = (colors[i].hex == selectedHex);
        if (sel) {
            out.uiOverlayRects.push_back(makeRectCmd(c, sr.inset(-3.f), (sr.w + 6.f) * 0.5f,
                Vec4::rgba(0, 0, 0, 0), themeFor(c).accentBlue, 2.f));
        }
        if (colors[i].hex == 0) {
            out.uiOverlayRects.push_back(makeRectCmd(c, sr, sr.w * 0.5f, Vec4::hex(0xf2f2f4),
                Vec4::rgba(0, 0, 0, .18f), 0.75f));
            Vec4 leftClip{sr.x, sr.y, sr.w * 0.5f, sr.h};
            out.uiOverlayRects.push_back(makeRectCmd(c, sr, sr.w * 0.5f, Vec4::hex(0x2c2c2e), {}, 0.f, {}, 0, 0, leftClip));
        } else {
            out.uiOverlayRects.push_back(makeRectCmd(c, sr, sr.w * 0.5f, Vec4::hex(colors[i].hex)));
        }
    }
}

void ProfilesSettingsPane::drawSymbolPopover(const ElementContext& c, DrawList& out, Rect anchor, Rect bounds, const std::string& selectedSym, float anim) {
    const float a = clampf(anim, 0.f, 1.f);
    if (a <= 0.01f) return;
    popoverSymbolRects_.clear();
    const auto& syms = ProfileStore::symbolPalette();
    const size_t startIdx = syms.size() > 5 ? 5 : 0;
    const size_t count = syms.size() - startIdx;
    // Reserve space for the arrow and the entire No Symbol row. Prefer the
    // normal seven columns and tighten the spacing before adding columns.
    const float below = bounds.bottom() - anchor.bottom() - 24.f;
    const float above = anchor.y - bounds.y - 24.f;
    const float available = std::max(below, above);
    const float noneH = 28.f, noneGap = 8.f, pad = 12.f, sz = 28.f;
    const float fixed = pad * 2.f + noneGap + noneH;
    int cols = 7;
    auto rowCount = [&] { return int((count + cols - 1) / cols); };
    while (fixed + rowCount() * (sz + 4.f) - 4.f > available &&
           cols < int(count) && pad * 2.f + (cols + 1) * (sz + 4.f) - 4.f <= bounds.w - 24.f)
        ++cols;
    const int rows = rowCount();
    const float gap = std::clamp(std::floor(std::min(
        (available - fixed - rows * sz) / std::max(1, rows - 1),
        (bounds.w - 24.f - pad * 2.f - cols * sz) / (cols - 1))), 4.f, 8.f);
    const float popW = pad * 2.f + float(cols) * sz + float(cols - 1) * gap;
    const float popH = pad * 2.f + float(rows) * sz + float(rows - 1) * gap + noneGap + noneH;
    float px = std::clamp(anchor.center().x - popW * 0.5f, bounds.x + 12.f, std::max(bounds.x + 12.f, bounds.right() - popW - 12.f));
    const bool openAbove = popH > below && above > below;
    float py = openAbove ? anchor.y - popH - 12.f : anchor.bottom() + 12.f;
    py = std::clamp(py, bounds.y + 8.f, std::max(bounds.y + 8.f, bounds.bottom() - popH - 8.f));
    const Rect box{std::floor(px), std::floor(py), popW, popH};
    symbolPopoverRect_ = box;
    const Vec2 beak{anchor.center().x, openAbove ? anchor.y - 2.f : anchor.bottom() + 2.f};

    DrawList::ScopedOverlayGroup popScope(out, DrawList::OverlayLayer::Menu);
    const auto xf = drawToolbarPopover(c, out, box, beak, a);
    const ScopedPopoverTransform content(out, xf, box);

    for (size_t k = 0; k < count; ++k) {
        const auto& entry = syms[startIdx + k];
        const int col = int(k % cols), row = int(k / cols);
        Rect sr{box.x + pad + float(col) * (sz + gap),
                box.y + pad + float(row) * (sz + gap), sz, sz};
        if (symbolPopoverOpen_) popoverSymbolRects_.push_back({entry.symbol, sr});
        const bool sel = (entry.symbol == selectedSym);
        const bool hov = !sel && sr.contains(c.mouse);
        Vec4 chipBg = sel ? Vec4::hex(0x007aff, 0.14f)
                          : (hov ? (c.darkMode ? Vec4::rgba(1, 1, 1, .16f) : Vec4::rgba(0, 0, 0, .11f))
                                 : (c.darkMode ? Vec4::rgba(1, 1, 1, .09f) : Vec4::rgba(0, 0, 0, .065f)));
        out.uiOverlayRects.push_back(makeRectCmd(c, sr, sr.w * 0.5f, chipBg,
            sel ? themeFor(c).accentBlue : Vec4{}, sel ? 2.f : 0.f));
        Vec4 glyphColor = sel ? themeFor(c).accentBlue
                              : (c.darkMode ? Vec4::rgba(1, 1, 1, .82f) : Vec4::rgba(0, 0, 0, .62f));
        putTextCmd(c, out, entry.symbol, sr.center().x, sr.center().y, 13.f, FontWeight::Medium,
                   glyphColor, 1, 2);
    }

    const float noneY = box.y + pad + float(rows) * sz + float(rows - 1) * gap + noneGap;
    Rect noneRect{box.x + pad, noneY, box.w - pad * 2.f, noneH};
    if (symbolPopoverOpen_) popoverSymbolRects_.push_back({"", noneRect});
    const bool noneSel = selectedSym.empty();
    const bool noneHov = !noneSel && noneRect.contains(c.mouse);
    Vec4 noneBg = noneSel ? Vec4::hex(0x007aff, 0.14f)
                          : (noneHov ? (c.darkMode ? Vec4::rgba(1, 1, 1, .16f) : Vec4::rgba(0, 0, 0, .11f))
                                     : (c.darkMode ? Vec4::rgba(1, 1, 1, .09f) : Vec4::rgba(0, 0, 0, .065f)));
    out.uiOverlayRects.push_back(makeRectCmd(c, noneRect, noneH * 0.5f, noneBg,
        noneSel ? themeFor(c).accentBlue : Vec4{}, noneSel ? 2.f : 0.f));
    Vec4 noneInk = noneSel ? themeFor(c).accentBlue
                           : (c.darkMode ? Vec4::rgba(1, 1, 1, .82f) : Vec4::rgba(0, 0, 0, .62f));
    putTextCmd(c, out, "sf:nosign", noneRect.center().x - 34.5f, noneRect.center().y, 13.f,
               FontWeight::Medium, noneInk, 1, 2);
    putTextCmd(c, out, "No Symbol", noneRect.center().x - 20.5f, noneRect.center().y, 12.f,
               FontWeight::Medium, noneInk, 0, 2);
}

void ProfilesSettingsPane::draw(const ElementContext& c, DrawList& out, Renderer& renderer,
                                const ThemeColors& tc, Rect pane,
                                ProfileStore& store, BookmarksStore& bookmarks,
                                const ExtensionRegistryStore& extensions) {
    if (!loaded_) reset(store, bookmarks);

    auto text = [&](const std::string& t, float x, float ty, Vec4 color, int align = 0,
                    float size = 13.f, FontWeight weight = FontWeight::Regular, Vec4 clip = {}) {
        putTextCmd(c, out, t, x, ty, size, weight, color, align, 2, clip);
    };

    profileRowRects_.clear();
    quickSymbolRects_.clear();
    addBtnRect_ = removeBtnRect_ = tabGeneralRect_ = tabExtensionsRect_ = nameFieldRect_ = {};
    colorButtonRect_ = symbolMoreRect_ = {};
    startBtn_.frame = createCancelBtn_.frame = createConfirmBtn_.frame = {};
    favoritesPopup_.frame = newWinPopup_.frame = newTabPopup_.frame = createExistingFolderPopup_.frame = {};

    // =========================================================================
    // 1. Onboarding empty state (matches macOS 27 Safari Profiles screenshot)
    // =========================================================================
    if (!store.isEnabled()) {
        const float cx = pane.center().x;
        float y = pane.y + 138.f;

        const Vec4 iconTint = c.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, 0.36f)
                                         : Vec4::rgba(0.f, 0.f, 0.f, 0.28f);
        text("sf:person.fill", cx - 56.f, y, iconTint, 1, 34.f, FontWeight::Regular);
        text("sf:person.crop.artframe", cx, y, iconTint, 1, 34.f, FontWeight::Regular);
        text("sf:graduationcap.fill", cx + 56.f, y, iconTint, 1, 34.f, FontWeight::Regular);
        y += 44.f;

        const float textW = std::min(510.f, pane.w - 96.f);
        const float textX = std::floor(cx - textW * 0.5f);
        const char* paragraphs[3] = {
            "Profiles allow you to keep your personal browsing separate from your work or school browsing.",
            "Your history, cookies, and website data will be separated based on which profile you are using. You can also manage your extensions independently per profile.",
            "When you start using Profiles, a Personal profile will be automatically created for you based on your current settings. You can name your second profile, give it an icon, and also set custom Favorites."
        };
        for (int p = 0; p < 3; ++p) {
            auto lines = wrapProfileLines(renderer, paragraphs[p], textW, 13.f, FontWeight::Regular);
            for (const auto& ln : lines) {
                text(ln, textX, y, tc.textSecondary, 0, 13.f, FontWeight::Regular);
                y += 18.f;
            }
            y += 10.f;
        }
        y += 6.f;

        const float btnW = measureBtnW(renderer, "Start Using Profiles", 156.f);
        startBtn_.config.label = "Start Using Profiles";
        startBtn_.frame = {std::floor(cx - btnW * 0.5f), y, btnW, 28.f};
        startBtn_.draw(c, out);
    } else {
        // =========================================================================
        // 2. Active split-pane Profiles manager (exact macOS 27 Safari layout)
        // =========================================================================
        const auto* cur = store.activeOrDefault(selectedId_);
        if (cur && cur->id != selectedId_) syncSelectedFields(store, bookmarks);

        // Top intro copy across full width
        float y = pane.y + 114.f;
        const auto introLines = wrapProfileLines(renderer,
            "Profiles allow you to keep your browsing separated. You may want to set up a profile for work or school. Your history, cookies, and website data will be separated per profile.",
            pane.w - 40.f, 13.f, FontWeight::Regular);
        for (const auto& ln : introLines) {
            text(ln, pane.x + 20.f, y, tc.textSecondary, 0, 13.f, FontWeight::Regular);
            y += 18.f;
        }
        y += 12.f;

        const float listTop = y;
        const float bottomFooterH = 44.f;
        const float listW = 208.f;
        const float listH = std::max(180.f, pane.bottom() - listTop - bottomFooterH);
        listBox_ = {pane.x + 20.f, listTop, listW, listH};

        // Left profile list glass container (matching Websites settings pane)
        drawSettingsGlassPanel(c, out, listBox_, 14.f);

        const Vec4 listClip{listBox_.x + 4.f, listBox_.y + 4.f, listBox_.w - 8.f, listBox_.h - 8.f};
        float ry = listBox_.y + 6.f;
        int selectedRowIdx = -1;
        for (size_t i = 0; i < store.profiles().size(); ++i) {
            const auto& p = store.profiles()[i];
            Rect row{listBox_.x + 6.f, ry, listBox_.w - 12.f, 30.f};
            profileRowRects_.push_back({p.id, row});
            if (p.id == selectedId_) selectedRowIdx = int(i);
            ry += 32.f;
        }
        if (selectedRowIdx >= 0) {
            if (!selectedRowYSnapped_) {
                selectedRowYSpring_.snap(float(selectedRowIdx));
                selectedRowYSnapped_ = true;
            } else {
                selectedRowYSpring_.target = float(selectedRowIdx);
            }
            const float pillY = listBox_.y + 6.f + selectedRowYSpring_.value * 32.f;
            Rect selPill{listBox_.x + 6.f, pillY, listBox_.w - 12.f, 30.f};
            out.uiOverlayRects.push_back(makeRectCmd(c, selPill, 8.5f, tc.accentBlue, {}, 0.f, {}, 0, 0, listClip));
        }
        for (size_t i = 0; i < store.profiles().size() && i < profileRowRects_.size(); ++i) {
            const auto& p = store.profiles()[i];
            const Rect& row = profileRowRects_[i].second;
            const bool sel = (p.id == selectedId_);
            const bool hov = !sel && row.contains(c.mouse);
            if (hov) {
                out.uiOverlayRects.push_back(makeRectCmd(c, row, 8.5f,
                    c.darkMode ? Vec4::hex(0xffffff, .08f) : Vec4::hex(0, .05f), {}, 0.f, {}, 0, 0, listClip));
            }
            const Vec4 iconColor = sel ? Vec4::hex(0xffffff) : tc.textSecondary;
            const Vec4 labelColor = sel ? Vec4::hex(0xffffff) : tc.textPrimary;
            const FontWeight labelWeight = sel ? FontWeight::Medium : FontWeight::Regular;
            if (!p.symbol.empty()) {
                text(p.symbol, row.x + 14.f, row.center().y, iconColor, 1, 12.f, FontWeight::Regular, listClip);
            }
            const std::string suffix = p.isPersonal() ? " (Default)" : "";
            const float available = row.w - 36.f - renderer.measureTextWidth(suffix, 12.5f, labelWeight);
            const std::string displayName = renderer.fitText(p.name, available, 12.5f, labelWeight) + suffix;
            text(displayName, row.x + 28.f, row.center().y, labelColor, 0, 12.5f, labelWeight, listClip);
        }

        // + | - Liquid Glass segmented pill BELOW the left list box
        Rect pmBar{listBox_.x, listBox_.bottom() + 10.f, 64.f, 24.f};
        addBtnRect_ = {pmBar.x, pmBar.y, 32.f, 24.f};
        removeBtnRect_ = {pmBar.x + 32.f, pmBar.y, 32.f, 24.f};
        const bool canRemove = cur && !cur->isPersonal();
        const bool pmInteractive = !createModalOpen_ && !deleteModalOpen_ && !colorPopoverOpen_ && !symbolPopoverOpen_;
        const bool pmPressed = pmInteractive && (pressedControl_ == 1 || (pressedControl_ == 2 && canRemove));
        const Rect pmHit = pmPressed ? (pressedControl_ == 1 ? addBtnRect_ : removeBtnRect_) : pmBar;
        GlassButtonState pmState = pmInteractive ? pmPress_.button(c, pmHit, pmPressed) : GlassButtonState{};
        const Vec2 pmOff = (pmState.enabled && c.windowActive) ? pmState.offset : Vec2{};
        drawGlassButtonFace(c, out, pmBar, pmState, true);
        out.uiOverlayRects.push_back(makeRectCmd(c,
            {pmBar.center().x - 0.25f + pmOff.x, pmBar.y + 4.f + pmOff.y, 0.5f, pmBar.h - 8.f}, 0.f, tc.separator));
        text("sf:plus", addBtnRect_.center().x + pmOff.x, addBtnRect_.center().y + pmOff.y,
             tc.textPrimary, 1, 12.f, FontWeight::Medium);
        text("sf:minus", removeBtnRect_.center().x + pmOff.x, removeBtnRect_.center().y + pmOff.y,
             canRemove ? tc.textPrimary : tc.textTertiary, 1, 12.f, FontWeight::Medium);

        // Right detail glass container with centered Liquid Glass General | Extensions segmented control
        const float cardX = listBox_.right() + 20.f;
        const float cardW = std::max(280.f, pane.right() - cardX - 20.f);
        Rect card{cardX, listTop + 14.f, cardW, listH - 14.f};
        drawSettingsGlassPanel(c, out, card, 14.f);

        const float segW = 176.f;
        Rect segBar{std::floor(card.center().x - segW * 0.5f), card.y - 13.f, segW, 26.f};
        segBarRect_ = segBar;
        tabGeneralRect_ = {segBar.x + 2.f, segBar.y + 2.f, 86.f, 22.f};
        tabExtensionsRect_ = {segBar.x + 88.f, segBar.y + 2.f, 86.f, 22.f};

        // macOS 27 Segmented Control: rounded-rect track + white-tinted rectangular Liquid Glass
        // resting thumb + expanded refractive Liquid Glass loupe lens on press/drag.
        out.uiOverlayRects.push_back(makeRectCmd(c, segBar, 7.f,
            c.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, .12f) : Vec4::hex(0xe8e8ea),
            c.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, .08f) : Vec4::rgba(0.f, 0.f, 0.f, .06f), 0.5f));

        const float segT = clampf(detailTabSpring_.value, 0.f, 1.f);
        const float lift = clampf(segLiftSpring_.value, 0.f, 1.f);
        const Rect baseThumb{lerpf(tabGeneralRect_.x, tabExtensionsRect_.x, segT), tabGeneralRect_.y,
                             lerpf(tabGeneralRect_.w, tabExtensionsRect_.w, segT), tabGeneralRect_.h};
        const float restAlpha = 1.f - lift;
        {
            DrawList::ScopedOverlayGroup segGroup(out, DrawList::OverlayLayer::Panel);
            if (restAlpha > 0.02f) {
                auto thumbGlass = makeGlassCmd(c, baseThumb, 5.5f, GlassVariant::ControlPill, {}, {},
                                               c.windowActive && segBar.contains(c.mouse), false);
                applyGlassButtonMaterial(c, thumbGlass, nullptr, false);
                thumbGlass.fillColor = c.darkMode ? Vec4::rgba(1.f, 1.f, 1.f, .24f)
                                                  : Vec4::rgba(1.f, 1.f, 1.f, .86f);
                thumbGlass.faceWhite = 1.f;
                thumbGlass.faceBlack = c.darkMode ? .06f : .02f;
                thumbGlass.rimHighlightAmount = (c.darkMode ? .26f : .50f) * c.optRim;
                thumbGlass.transparency = 1.f - restAlpha;
                out.glassOverlay.push_back(thumbGlass);
            }
            text("General", tabGeneralRect_.center().x, tabGeneralRect_.center().y,
                 tc.textPrimary, 1, 13.f, FontWeight::Regular);
            text("Extensions", tabExtensionsRect_.center().x, tabExtensionsRect_.center().y,
                 tc.textPrimary, 1, 13.f, FontWeight::Regular);
        }

        if (lift > 0.02f) {
            const float padX = 7.f * lift;
            const float padY = 5.f * lift;
            const Rect lensRect{baseThumb.x - padX, baseThumb.y - padY,
                                baseThumb.w + padX * 2.f, baseThumb.h + padY * 2.f};
            const float lensRadius = lerpf(5.5f, 8.f, lift);
            auto lens = makeGlassCmd(c, lensRect, lensRadius, GlassVariant::LensKnob,
                                     {}, {}, true, true, false, 1.f, 1.f, 1.f);
            lens.refractionAmount *= lift;
            lens.dispersion *= lift;
            lens.rimHighlightAmount *= lift;
            lens.shadowAlpha *= lift;
            // glassTopLens runs before panels. Sample the labels in the next panel pass.
            DrawList::ScopedOverlayGroup lensGroup(out, DrawList::OverlayLayer::Panel);
            out.glassOverlay.push_back(lens);
        }

        const float tabEase = 1.f - std::pow(1.f - clampf(detailContentAnim_, 0.f, 1.f), 3.f);
        const float tabSlideX = (1.f - tabEase) * 8.f * float(detailContentDir_);
        const Vec4 cardClip{card.x + 2.f, card.y + 16.f, card.w - 4.f, card.h - 18.f};

        if (cur) {
            float fy = card.y + 28.f;
            if (detailTab_ == 0) {
                const float labelRight = card.x + 242.f + tabSlideX;
                const float ctrlX = labelRight + 10.f;
                const float ctrlW = std::max(180.f, card.right() - ctrlX - 24.f);
                auto label = [&](const char* lbl, float rowY) {
                    Vec4 col = tc.textPrimary;
                    col.w *= tabEase;
                    text(lbl, labelRight, rowY + 12.f, col, 2, 13.f, FontWeight::Regular, cardClip);
                };

                // Name
                label("Name:", fy);
                nameFieldRect_ = {ctrlX, fy, std::min(246.f, ctrlW), 24.f};
                TextFieldConfig nameCfg;
                nameCfg.useGlassSurface = false;
                nameCfg.cornerRadius = 6.f;
                nameCfg.fontSize = 13.f;
                nameCfg.fontWeight = FontWeight::Regular;
                nameCfg.showClearButton = false;
                nameCfg.fillColor = c.darkMode ? Vec4::hex(0x1e1e1e) : Vec4::hex(0xffffff);
                nameCfg.borderColor = c.darkMode ? Vec4::rgba(1, 1, 1, .18f) : Vec4::rgba(0, 0, 0, .16f);
                nameCfg.borderWidth = 0.75f;
                nameCfg.showFocusRing = false;
                auto editCtx = c;
                editCtx.pointerDown &= nameEdit_.mouseSelecting;
                drawTextField(editCtx, out, renderer, tc, nameFieldRect_, nameEdit_, "Profile Name",
                              nameFocused_, {}, -1, 6, -1, -1, 1, true, "", &nameCfg);
                if (nameFocusAnim_ > 0.01f && c.windowActive) {
                    const float fe = 1.f - std::pow(1.f - clampf(nameFocusAnim_, 0.f, 1.f), 3.f);
                    const float expand = lerpf(-4.5f, -1.25f, fe);
                    const float rad = 6.f - expand;
                    Vec4 halo = tc.accentBlue; halo.w = 0.36f * fe;
                    Vec4 rim = tc.accentBlue; rim.w = 0.88f * fe;
                    out.uiOverlayRects.push_back(makeRectCmd(c, nameFieldRect_.inset(expand), rad, {}, halo, 3.f));
                    out.uiOverlayRects.push_back(makeRectCmd(c, nameFieldRect_.inset(expand * 0.4f), 6.f - expand * 0.4f, {}, rim, 1.25f));
                }
                fy += 36.f;

                // Symbol (5 quick circles + "..." popover button)
                label("Symbol:", fy + 3.f);
                if (!createModalOpen_) drawQuickSymbolRow(c, out, tc, ctrlX, fy, cur->symbol);
                fy += 42.f;

                // Color (single pill button opening 4x4 color popover)
                label("Color:", fy);
                if (!createModalOpen_) {
                    colorButtonRect_ = {ctrlX, fy, 42.f, 24.f};
                    drawColorPill(c, out, colorButtonRect_, cur->colorHex, colorPopoverOpen_);
                }
                fy += 36.f;

                // Favorites
                label("Favorites:", fy);
                favoritesPopup_.frame = {ctrlX, fy, settingsPopupContentWidth(favoritesPopup_, &renderer, 76.f, ctrlW), 24.f};
                favoritesPopup_.onCommit = [this, &store, &bookmarks](int id) {
                    if (id < 1 || id > int(folderOptions_.size())) return;
                    if (const auto* p = store.find(selectedId_)) {
                        BrowserProfileConfig upd = *p;
                        upd.favoritesFolder = folderOptions_[id - 1];
                        if (store.updateProfile(upd)) {
                            syncSelectedFields(store, bookmarks);
                            if (onProfilesChanged) onProfilesChanged();
                        }
                    }
                };
                if (!favoritesPopup_.isOpen()) favoritesPopup_.draw(c, out, &renderer);
                fy += 34.f;

                // New windows open with
                label("New windows open with:", fy);
                newWinPopup_.frame = {ctrlX, fy, settingsPopupContentWidth(newWinPopup_, &renderer, 76.f, ctrlW), 24.f};
                newWinPopup_.onCommit = [this, &store](int id) {
                    if (id < 1 || id > 4) return;
                    if (const auto* p = store.find(selectedId_)) {
                        BrowserProfileConfig upd = *p;
                        upd.newWindowOpensWith = id - 1;
                        if (store.updateProfile(upd) && onProfilesChanged) onProfilesChanged();
                    }
                };
                if (!newWinPopup_.isOpen()) newWinPopup_.draw(c, out, &renderer);
                fy += 34.f;

                // New tabs open with
                label("New tabs open with:", fy);
                newTabPopup_.frame = {ctrlX, fy, settingsPopupContentWidth(newTabPopup_, &renderer, 76.f, ctrlW), 24.f};
                newTabPopup_.onCommit = [this, &store](int id) {
                    if (id < 1 || id > 4) return;
                    if (const auto* p = store.find(selectedId_)) {
                        BrowserProfileConfig upd = *p;
                        upd.newTabOpensWith = id - 1;
                        if (store.updateProfile(upd) && onProfilesChanged) onProfilesChanged();
                    }
                };
                if (!newTabPopup_.isOpen()) newTabPopup_.draw(c, out, &renderer);

                // Open popups / popovers on top (animated open + close)
                for (auto* popup : {&favoritesPopup_, &newWinPopup_, &newTabPopup_}) {
                    if (popup->isOpen()) popup->draw(c, out, &renderer);
                }
                if (!createModalOpen_) {
                    if (colorPopoverOpen_) { lastColorAnchor_ = colorButtonRect_; lastColorHex_ = cur->colorHex; }
                    if (symbolPopoverOpen_) { lastSymbolAnchor_ = symbolMoreRect_; lastSymbol_ = cur->symbol; }
                    if (colorPopoverAnim_.value > 0.01f && lastColorAnchor_.w > 0.f)
                        drawColorPopover(c, out, lastColorAnchor_, pane, lastColorHex_, colorPopoverAnim_.value);
                    if (symbolPopoverAnim_.value > 0.01f && lastSymbolAnchor_.w > 0.f)
                        drawSymbolPopover(c, out, lastSymbolAnchor_, pane, lastSymbol_, symbolPopoverAnim_.value);
                }
            } else {
                // Extensions sub-tab
                Vec4 subCol = tc.textSecondary;
                subCol.w *= tabEase;
                const std::string prefix = "Choose which extensions are enabled for \"", suffix = "\":";
                const float available = card.w - 28.f
                    - renderer.measureTextWidth(prefix + suffix, 12.5f, FontWeight::Regular);
                text(prefix + renderer.fitText(cur->name, available, 12.5f, FontWeight::Regular) + suffix,
                     card.x + 20.f + tabSlideX, fy, subCol, 0, 12.5f, FontWeight::Regular, cardClip);
                fy += 20.f;
                Rect box{card.x + 16.f + tabSlideX, fy, card.w - 32.f, std::max(100.f, card.bottom() - fy - 16.f)};
                const Vec4 extBoxBg = c.darkMode ? Vec4::rgba(1, 1, 1, .04f * tabEase) : Vec4::rgba(0, 0, 0, .03f * tabEase);
                const Vec4 extBoxBorder = c.darkMode ? Vec4::rgba(1, 1, 1, .10f * tabEase) : Vec4::rgba(0, 0, 0, .08f * tabEase);
                out.uiOverlayRects.push_back(makeRectCmd(c, box, 10.f, extBoxBg, extBoxBorder, 0.75f, {}, 0, 0, cardClip));
                const auto& exts = extensions.extensions();
                if (exts.empty()) {
                    text("No extensions installed.", box.center().x, box.center().y, subCol, 1, 13.f, FontWeight::Regular, cardClip);
                } else {
                    extScroll_.frame = box;
                    extScroll_.contentSize = {box.w, float(exts.size()) * 30.f + 12.f};
                    float ey = box.y + 8.f - extScroll_.offset().y;
                    for (const auto& ext : exts) {
                        auto& cb = extChecks_[ext.id];
                        cb.overlay = true;
                        cb.label = ext.name;
                        cb.setChecked(store.isExtensionEnabled(cur->id, ext.id), true);
                        cb.frame = {box.x + 12.f, ey, box.w - 24.f, 24.f};
                        if (cb.frame.bottom() >= box.y && cb.frame.y <= box.bottom()) cb.draw(c, out);
                        ey += 30.f;
                    }
                    extScroll_.draw(c, out);
                }
            }
        }
    }

}

void ProfilesSettingsPane::drawQuickSymbolRow(const ElementContext& c, DrawList& out, const ThemeColors& tc,
                                              float sx, float sy, const std::string& activeSym) {
    const auto& syms = ProfileStore::symbolPalette();
    const float sz = 30.f, gap = 10.f;
    bool matchedQuick = false;
    for (size_t i = 0; i < 5 && i < syms.size(); ++i) {
        Rect sr{sx + float(i) * (sz + gap), sy, sz, sz};
        quickSymbolRects_.push_back({syms[i].symbol, sr});
        const bool sel = (syms[i].symbol == activeSym);
        if (sel) matchedQuick = true;
        const bool hov = !sel && sr.contains(c.mouse);
        if (sel) {
            out.uiOverlayRects.push_back(makeRectCmd(c, sr.inset(-2.f), (sz + 4.f) * 0.5f,
                Vec4::rgba(0, 0, 0, 0), tc.accentBlue, 2.f));
        }
        const Vec4 chipBg = sel ? Vec4::hex(0x007aff, 0.12f)
                          : (hov ? (c.darkMode ? Vec4::rgba(1, 1, 1, .16f) : Vec4::rgba(0, 0, 0, .11f))
                                 : (c.darkMode ? Vec4::rgba(1, 1, 1, .09f) : Vec4::rgba(0, 0, 0, .068f)));
        out.uiOverlayRects.push_back(makeRectCmd(c, sr, sz * 0.5f, chipBg));
        putTextCmd(c, out, syms[i].symbol, sr.center().x, sr.center().y, 13.5f, FontWeight::Medium,
                   sel ? tc.accentBlue : (c.darkMode ? Vec4::rgba(1, 1, 1, .78f) : Vec4::rgba(0, 0, 0, .56f)), 1, 2);
    }
    symbolMoreRect_ = {sx + 5.f * (sz + gap), sy, sz, sz};
    const bool moreActive = symbolPopoverOpen_ || !matchedQuick;
    const bool moreHov = !moreActive && symbolMoreRect_.contains(c.mouse);
    if (!matchedQuick) {
        out.uiOverlayRects.push_back(makeRectCmd(c, symbolMoreRect_.inset(-2.f), (sz + 4.f) * 0.5f,
            Vec4::rgba(0, 0, 0, 0), tc.accentBlue, 2.f));
    }
    const Vec4 moreBg = moreActive ? Vec4::hex(0x007aff, 0.16f)
                      : (moreHov ? (c.darkMode ? Vec4::rgba(1, 1, 1, .16f) : Vec4::rgba(0, 0, 0, .11f))
                                 : (c.darkMode ? Vec4::rgba(1, 1, 1, .09f) : Vec4::rgba(0, 0, 0, .068f)));
    out.uiOverlayRects.push_back(makeRectCmd(c, symbolMoreRect_, sz * 0.5f, moreBg));
    const std::string moreIcon = !matchedQuick ? (activeSym.empty() ? "sf:nosign" : activeSym) : "sf:ellipsis";
    putTextCmd(c, out, moreIcon, symbolMoreRect_.center().x, symbolMoreRect_.center().y,
               13.5f, FontWeight::Semibold,
               moreActive ? tc.accentBlue : (c.darkMode ? Vec4::rgba(1, 1, 1, .78f) : Vec4::rgba(0, 0, 0, .56f)), 1, 2);
}

void ProfilesSettingsPane::drawModals(const ElementContext& c, DrawList& out, Renderer& renderer,
                                      const ThemeColors& tc, Rect pane) {
    // =========================================================================
    // 3. Create Profile modal sheet (uses lg::ModalSheet with native elastic drag)
    // =========================================================================
    if (createSheet_.isRendered()) {
        createSheet_.margin = std::max(8.f, std::min(56.f, (c.vpH - createSheet_.size.y) * 0.42f));
        createSheet_.content = [&](const ElementContext& sc, DrawList& dl, Rect sheetRect, ControlState) {
            createModalRect_ = sheetRect;
            const Vec4 modalBorder = sc.darkMode ? Vec4::rgba(1, 1, 1, .16f) : Vec4::rgba(0, 0, 0, .12f);
            const float lblRight = sheetRect.x + 114.f;
            const float ctrlX = lblRight + 10.f;
            const float ctrlW = sheetRect.right() - ctrlX - 24.f;
            float my = sheetRect.y + 22.f;

            auto mText = [&](const std::string& s, float x, float ty, Vec4 col, int align = 0,
                             float sz = 13.5f, FontWeight w = FontWeight::Regular) {
                putTextCmd(sc, dl, s, x, ty, sz, w, col, align, 2);
            };

            mText("Name:", lblRight, my + 13.f, tc.textPrimary, 2);
            createNameRect_ = {ctrlX, my, ctrlW, 26.f};
            TextFieldConfig ncfg;
            ncfg.useGlassSurface = false;
            ncfg.cornerRadius = 7.f;
            ncfg.fontSize = 13.5f;
            ncfg.fontWeight = FontWeight::Regular;
            ncfg.showClearButton = false;
            ncfg.fillColor = sc.darkMode ? Vec4::hex(0x1c1c1e) : Vec4::hex(0xffffff);
            ncfg.borderColor = modalBorder;
            ncfg.borderWidth = 0.75f;
            ncfg.showFocusRing = false;
            auto mEditCtx = sc;
            mEditCtx.pointerDown &= createNameEdit_.mouseSelecting;
            drawTextField(mEditCtx, dl, renderer, tc, createNameRect_, createNameEdit_, "Profile Name",
                          createNameFocused_, {}, -1, 7, -1, -1, 1, true, "", &ncfg);
            if (createNameFocusAnim_ > 0.01f && sc.windowActive) {
                const float fe = 1.f - std::pow(1.f - clampf(createNameFocusAnim_, 0.f, 1.f), 3.f);
                const float expand = lerpf(-4.5f, -1.25f, fe);
                const float rad = 7.f - expand;
                Vec4 halo = tc.accentBlue; halo.w = 0.36f * fe;
                Vec4 rim = tc.accentBlue; rim.w = 0.88f * fe;
                dl.uiOverlayRects.push_back(makeRectCmd(sc, createNameRect_.inset(expand), rad, {}, halo, 3.f));
                dl.uiOverlayRects.push_back(makeRectCmd(sc, createNameRect_.inset(expand * 0.4f), 7.f - expand * 0.4f, {}, rim, 1.25f));
            }
            my += 38.f;

            mText("Symbol:", lblRight, my + 15.f, tc.textPrimary, 2);
            drawQuickSymbolRow(sc, dl, tc, ctrlX, my, createSymbol_);
            my += 44.f;

            mText("Color:", lblRight, my + 12.f, tc.textPrimary, 2);
            colorButtonRect_ = {ctrlX, my, 42.f, 24.f};
            drawColorPill(sc, dl, colorButtonRect_, createColorHex_, colorPopoverOpen_);
            my += 36.f;

            mText("Favorites:", lblRight, my + 9.f, tc.textPrimary, 2);
            auto drawRadio = [&](Rect row, bool checked, const char* lbl) {
                Rect dot{row.x, row.center().y - 7.5f, 15.f, 15.f};
                if (checked) {
                    dl.uiOverlayRects.push_back(makeRectCmd(sc, dot, 7.5f, tc.accentBlue));
                    dl.uiOverlayRects.push_back(makeRectCmd(sc, dot.inset(4.5f), 3.f, Vec4::hex(0xffffff)));
                } else {
                    dl.uiOverlayRects.push_back(makeRectCmd(sc, dot, 7.5f,
                        sc.darkMode ? Vec4::rgba(1, 1, 1, .14f) : Vec4::rgba(0, 0, 0, .09f),
                        sc.darkMode ? Vec4::rgba(1, 1, 1, .20f) : Vec4::rgba(0, 0, 0, .14f), 0.75f));
                }
                mText(lbl, dot.right() + 8.f, row.center().y, tc.textPrimary, 0);
            };
            createRadioNewRect_ = {ctrlX, my, ctrlW, 20.f};
            drawRadio(createRadioNewRect_, createNewFolder_, "Create new bookmarks folder");
            my += 26.f;
            createRadioExistingRect_ = {ctrlX, my, ctrlW, 20.f};
            drawRadio(createRadioExistingRect_, !createNewFolder_, "Use existing folder:");
            my += 24.f;

            const float existW = settingsPopupContentWidth(createExistingFolderPopup_, &renderer, 76.f, ctrlW - 22.f);
            createExistingFolderPopup_.frame = {ctrlX + 22.f, my, existW, 24.f};
            createExistingFolderPopup_.setEnabled(!createNewFolder_);
            if (!createExistingFolderPopup_.isOpen()) createExistingFolderPopup_.draw(sc, dl, &renderer);

            const float footY = sheetRect.bottom() - 42.f;
            const bool canCreate = !trimProfileInput(createNameEdit_.text).empty();
            if (createConfirmBtn_.emphasized != canCreate) {
                configureGlassCapsuleButton(createConfirmBtn_, "Create Profile", canCreate, 28.f);
                createConfirmBtn_.config.fontWeight = FontWeight::Medium;
            }
            createConfirmBtn_.setEnabled(canCreate);
            createConfirmBtn_.frame = {sheetRect.right() - 20.f - 116.f, footY, 116.f, 28.f};
            createCancelBtn_.frame = {createConfirmBtn_.frame.x - 10.f - 78.f, footY, 78.f, 28.f};

            createCancelBtn_.draw(sc, dl);
            createConfirmBtn_.draw(sc, dl);

            if (createExistingFolderPopup_.isOpen()) createExistingFolderPopup_.draw(sc, dl, &renderer);
            if (colorPopoverOpen_) { lastColorAnchor_ = colorButtonRect_; lastColorHex_ = createColorHex_; }
            if (symbolPopoverOpen_) { lastSymbolAnchor_ = symbolMoreRect_; lastSymbol_ = createSymbol_; }
            if (colorPopoverAnim_.value > 0.01f && lastColorAnchor_.w > 0.f)
                drawColorPopover(sc, dl, lastColorAnchor_, pane, lastColorHex_, colorPopoverAnim_.value);
            if (symbolPopoverAnim_.value > 0.01f && lastSymbolAnchor_.w > 0.f)
                drawSymbolPopover(sc, dl, lastSymbolAnchor_, pane, lastSymbol_, symbolPopoverAnim_.value);
        };
        drawBrowserSheet(createSheet_, c, out);
    }

    // =========================================================================
    // 4. Delete Profile confirmation modal sheet (iconless Liquid Glass alert
    //    with native ModalSheet translation and rebound)
    // =========================================================================
    if (deleteSheet_.isRendered()) {
        constexpr float panelW = 256.f;
        constexpr float padX = 18.f;
        constexpr float padTop = 20.f;
        constexpr float padBottom = 16.f;
        constexpr float innerW = panelW - padX * 2.f;
        constexpr float headLineH = 16.5f;
        constexpr float bodyLineH = 15.f;
        constexpr float btnH = 28.f;
        constexpr float btnGap = 8.f;

        const std::string headline = deleteTargetLastCustom_
            ? ("Are you sure you want to permanently delete “" + deleteTargetName_ + "” and stop using Profiles?")
            : ("Are you sure you want to permanently delete “" + deleteTargetName_ + "”?");
        const std::string body =
            "Deleting this profile will remove history, cookies, and other website data associated with this profile.";
        const auto headLines = wrapProfileLines(renderer, headline, innerW, 13.f, FontWeight::Bold);
        const auto bodyLines = wrapProfileLines(renderer, body, innerW, 11.5f, FontWeight::Regular);
        const float naturalH = padTop + float(headLines.size()) * headLineH + 8.f +
                               float(bodyLines.size()) * bodyLineH + 16.f +
                               btnH * 2.f + btnGap + padBottom;
        deleteSheet_.size = {panelW, std::max(196.f, std::round(naturalH))};
        deleteSheet_.margin = 16.f;
        deleteSheet_.verticalAlignment = 0.50f;
        deleteSheet_.style.fillColor = c.darkMode ? Vec4::hex(0x323236, .84f) : Vec4::hex(0xfefefe, .88f);
        deleteSheet_.style.shadowAlpha = c.darkMode ? 0.28f : 0.14f;
        deleteSheet_.style.rimHighlightAmount = 0.f;
        deleteSheet_.style.hdrRestingRimStrength = 0.f;
        deleteSheet_.style.hdrRestingSheenOpacity = 0.f;

        deleteSheet_.content = [&](const ElementContext& sc, DrawList& dl, Rect sh, ControlState) {
            float my = sh.y + padTop;
            for (const auto& ln : headLines) {
                putTextCmd(sc, dl, ln, sh.x + padX, my + headLineH * 0.5f, 13.f, FontWeight::Bold, tc.textPrimary, 0, 2);
                my += headLineH;
            }
            my += 8.f;
            for (const auto& ln : bodyLines) {
                putTextCmd(sc, dl, ln, sh.x + padX, my + bodyLineH * 0.5f, 11.5f, FontWeight::Regular, tc.textPrimary, 0, 2);
                my += bodyLineH;
            }

            deleteCancelRect_ = {sh.x + padX, sh.bottom() - padBottom - btnH, innerW, btnH};
            deleteConfirmRect_ = {sh.x + padX, deleteCancelRect_.y - btnGap - btnH, innerW, btnH};

            const bool delHov = sc.windowActive && deleteConfirmRect_.contains(sc.mouse);
            const bool delDown = delHov && deletePressedBtn_ == 1;
            const Vec4 delBg = sc.darkMode
                ? Vec4::rgba(1.f, 0.27f, 0.23f, delDown ? 0.36f : delHov ? 0.28f : 0.22f)
                : Vec4::rgba(1.f, 0.23f, 0.19f, delDown ? 0.28f : delHov ? 0.21f : 0.15f);
            dl.uiOverlayRects.push_back(makeRectCmd(sc, deleteConfirmRect_, btnH * 0.5f, delBg));
            const Vec4 delInk = sc.darkMode ? Vec4::hex(0xff5a52) : Vec4::hex(0xd93025);
            putTextCmd(sc, dl, deleteTargetLastCustom_ ? "Delete and Stop Using Profiles" : "Delete Profile",
                       deleteConfirmRect_.center().x, deleteConfirmRect_.center().y,
                       13.f, FontWeight::Semibold, delInk, 1, 2);

            const bool canHov = sc.windowActive && deleteCancelRect_.contains(sc.mouse);
            const bool canDown = canHov && deletePressedBtn_ == 2;
            const Vec4 canBg = sc.darkMode
                ? Vec4::rgba(1.f, 1.f, 1.f, canDown ? 0.22f : canHov ? 0.16f : 0.11f)
                : Vec4::rgba(0.f, 0.f, 0.f, canDown ? 0.16f : canHov ? 0.11f : 0.07f);
            dl.uiOverlayRects.push_back(makeRectCmd(sc, deleteCancelRect_, btnH * 0.5f, canBg));
            putTextCmd(sc, dl, "Cancel", deleteCancelRect_.center().x, deleteCancelRect_.center().y,
                       13.f, FontWeight::Regular, tc.textPrimary, 1, 2);
        };

        const size_t dimmerIdx = out.uiOverlayRects.size();
        deleteSheet_.draw(c, out);
        if (deleteSheet_.dimBackdrop && dimmerIdx < out.uiOverlayRects.size()) {
            auto& dimmer = out.uiOverlayRects[dimmerIdx];
            if (dimmer.w == c.vpW && dimmer.h == c.vpH)
                dimmer.fillColor.w *= c.darkMode ? .68f : .40f;
        }
    }
}

} // namespace safarium
