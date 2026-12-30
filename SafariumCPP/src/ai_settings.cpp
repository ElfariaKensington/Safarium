#include "ai_settings.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <tuple>

namespace safarium {
using namespace lg;

namespace {
AIFeature feature(int i) {
    return i == 0 ? AIFeature::DescribedExtension : AIFeature::NotifyMe;
}

std::string formatRelativeUsed(double epochSeconds) {
    if (epochSeconds <= 0.0) return {};
    const double nowSec = std::chrono::duration<double>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const double delta = std::max(0.0, nowSec - epochSeconds);
    if (delta < 60.0) return " · used just now";
    if (delta < 3600.0) return " · used " + std::to_string(int(delta / 60.0)) + "m ago";
    if (delta < 86400.0) return " · used " + std::to_string(int(delta / 3600.0)) + "h ago";
    return " · used " + std::to_string(int(delta / 86400.0)) + "d ago";
}

std::vector<std::string> wrapLines(Renderer& renderer, const std::string& text, float maxW,
                                   float size, FontWeight weight) {
    std::vector<std::string> lines;
    std::string rem = text;
    while (!rem.empty()) {
        size_t n = rem.size();
        while (n > 1 && renderer.measureTextWidth(rem.substr(0, n), size, weight) > maxW) {
            auto sp = rem.rfind(' ', n - 1);
            if (sp == std::string::npos || sp == 0) break;
            n = sp;
        }
        lines.push_back(rem.substr(0, n));
        rem.erase(0, std::min(rem.size(), n + (n < rem.size() && rem[n] == ' ' ? 1u : 0u)));
    }
    return lines;
}

float measureButtonWidth(Renderer& renderer, const std::string& label, float minW = 68.f) {
    return std::ceil(std::max(minW, renderer.measureTextWidth(label, 13.f, FontWeight::Regular) + 26.f));
}
} // namespace

void AISettingsPane::applyCLIModels(Form& form, const std::string& savedModel,
                                    const std::string& savedThinking,
                                    std::vector<CLIModelOption> models) {
    form.models = std::move(models);
    form.cliModel.close();
    form.cliModel.contextMenu.items.clear();
    configureSettingsPopup(form.cliModel);
    configureSettingsPopup(form.thinking);

    const bool usesFlag = cliUsesThinkingFlag(form.selected);
    int selected = 0;
    for (size_t i = 0; i < form.models.size(); ++i) {
        const auto& opt = form.models[i];
        form.cliModel.addItem(opt.title, int(i + 1));
        if (opt.id == savedModel) {
            selected = int(i);
        } else if (!usesFlag && !opt.thinkingLevels.empty()) {
            std::string base, level;
            if (splitCLIThinkingSuffix(savedModel, base, level) && base == opt.id &&
                std::find(opt.thinkingLevels.begin(), opt.thinkingLevels.end(), level) != opt.thinkingLevels.end()) {
                selected = int(i);
            }
        }
    }
    if (!form.models.empty()) {
        form.selectedBaseModel = form.models[selected].id;
        form.cliModel.setValue(selected + 1);
    } else {
        form.selectedBaseModel.clear();
    }
    loadThinking(form, savedModel, savedThinking);
}

bool AISettingsPane::pollPendingModels() {
    bool changed = false;
    std::lock_guard<std::mutex> lock(fetchInbox_->mu);
    for (int i = 0; i < 2; ++i) {
        if (!fetchInbox_->hasPending[i]) continue;
        fetchInbox_->hasPending[i] = false;
        auto& form = forms_[i];
        if (fetchInbox_->pendingGen[i] != form.fetchGen) continue;
        if (form.shared || !providerInfo(form.selected).isCLI || !form.cliInstalled) continue;
        // Avoid yanking the popup menu while the user is actively holding it open.
        if (form.cliModel.isOpen() || form.thinking.isOpen()) {
            fetchInbox_->hasPending[i] = true;
            continue;
        }
        applyCLIModels(form, form.model.text, form.selectedThinking, std::move(fetchInbox_->pending[i]));
        changed = true;
    }
    return changed;
}

void AISettingsPane::load(int formIndex, AIFeature f, AIProviderStore& store, bool autoSaveCLI) {
    auto& form = forms_[formIndex];
    form.focus = 0;
    form.status.clear();
    form.statusError = false;
    ++form.fetchGen;
    auto config = store.configuration(f, form.selected);
    form.model.setText(config.model);
    form.endpoint.setText(config.endpoint);
    form.key.enableSecureEntry();
    form.key.setText("");
    const auto& info = providerInfo(form.selected);
    form.cliModel.close();
    form.thinking.close();
    form.cliModel.contextMenu.items.clear();
    form.thinking.contextMenu.items.clear();
    form.cliModel.frame = form.thinking.frame = {};
    form.selectedBaseModel.clear();
    form.selectedThinking.clear();
    form.levels.clear();
    configureGlassCapsuleButton(form.actionBtn, "Save Provider");
    form.actionBtn.frame = {};

    if (info.isCLI && !form.shared) {
        form.cliInstalled = !cliExecutable(form.selected).empty();
        if (form.cliInstalled) {
            applyCLIModels(form, config.model, config.thinking, cliModels(form.selected, false));
            if (autoSaveCLI) {
                std::string err;
                const std::string savedThinking = cliUsesThinkingFlag(form.selected) ? form.selectedThinking : std::string();
                store.save(f, {form.selected, form.model.text, "", savedThinking}, "", err);
            }
            const uint64_t gen = form.fetchGen;
            auto inbox = fetchInbox_;
            inbox->inFlight.fetch_add(1);
            fetchCLIModelsAsync(form.selected, [inbox, formIndex, gen](std::vector<CLIModelOption> fresh) {
                if (!fresh.empty()) {
                    std::lock_guard<std::mutex> lock(inbox->mu);
                    inbox->pending[formIndex] = std::move(fresh);
                    inbox->pendingGen[formIndex] = gen;
                    inbox->hasPending[formIndex] = true;
                }
                inbox->inFlight.fetch_sub(1);
            });
        } else {
            form.actionBtn.config.label = "Check Again";
        }
        return;
    }

    if (!info.isCLI && !form.shared) {
        form.actionBtn.config.label = "Save Provider";
        std::string error;
        auto key = store.credential(f, form.selected, error);
        if (key) form.key.setText(*key);
        if (!error.empty()) {
            form.status = error;
            form.statusError = true;
        }
    }
}

void AISettingsPane::loadThinking(Form& form, const std::string& savedModel, const std::string& savedThinking) {
    form.thinking.close();
    form.thinking.contextMenu.items.clear();
    form.thinking.frame = {};
    form.levels.clear();

    auto it = std::find_if(form.models.begin(), form.models.end(),
                           [&](const auto& model) { return model.id == form.selectedBaseModel; });
    if (it == form.models.end() || it->thinkingLevels.empty()) {
        form.selectedThinking.clear();
        if (it != form.models.end()) form.model.setText(it->id);
        return;
    }

    const bool usesFlag = cliUsesThinkingFlag(form.selected);
    std::string chosen;
    if (usesFlag) {
        form.levels.push_back("");
        const std::string defTitle = it->defaultThinking.empty()
            ? "Default"
            : ("Default (" + cliThinkingTitle(it->defaultThinking) + ")");
        form.thinking.addItem(defTitle, 1);
        chosen = savedThinking;
    } else {
        std::string base, level;
        if (splitCLIThinkingSuffix(savedModel, base, level) && base == it->id &&
            std::find(it->thinkingLevels.begin(), it->thinkingLevels.end(), level) != it->thinkingLevels.end()) {
            chosen = level;
        } else if (!it->defaultThinking.empty()) {
            chosen = it->defaultThinking;
        } else {
            chosen = it->thinkingLevels.back();
        }
    }

    int selected = 0;
    for (const auto& lvl : it->thinkingLevels) {
        form.levels.push_back(lvl);
        form.thinking.addItem(cliThinkingTitle(lvl), int(form.levels.size()));
        if (lvl == chosen) selected = int(form.levels.size()) - 1;
    }
    form.selectedThinking = form.levels[selected];
    form.thinking.setValue(selected + 1);

    if (usesFlag) {
        form.model.setText(it->id);
    } else {
        form.model.setText(it->id + "-" + form.selectedThinking);
    }
}

void AISettingsPane::saveCLI(int i, AIProviderStore& store) {
    auto& form = forms_[i];
    std::string error;
    const std::string savedThinking = cliUsesThinkingFlag(form.selected) ? form.selectedThinking : std::string();
    if (store.save(feature(i), {form.selected, form.model.text, "", savedThinking}, "", error)) {
        form.status.clear();
        form.statusError = false;
    } else {
        form.status = error;
        form.statusError = true;
    }
}

void AISettingsPane::syncCheckboxes(const AIGate& gate, const BrowserSettingsData& prefs, bool snap) {
    const std::string appName = prefs.effectiveAppName();
    gateEnabledCheck_.overlay = allowPrivateCheck_.overlay = allowScriptsCheck_.overlay = true;
    gateEnabledCheck_.config.animate = allowPrivateCheck_.config.animate = allowScriptsCheck_.config.animate = true;
    const Vec4 noBorder = Vec4::rgba(0.f, 0.f, 0.f, 0.f);
    gateEnabledCheck_.config.borderColor = allowPrivateCheck_.config.borderColor = allowScriptsCheck_.config.borderColor = noBorder;
    gateEnabledCheck_.label = "Allow AI assistants to control " + appName;
    allowPrivateCheck_.label = "Let AIs see and use Private windows";
    allowScriptsCheck_.label = "Let AIs run JavaScript in web pages";
    gateEnabledCheck_.setChecked(gate.enabled(), snap);
    allowPrivateCheck_.setChecked(prefs.aiAllowPrivate, snap);
    allowScriptsCheck_.setChecked(prefs.aiAllowScripts, snap);
}

void AISettingsPane::reset(AIProviderStore& store, const BrowserSettingsData* prefs) {
    close();
    invalidateCLIModelCache(AIProvider::Antigravity);
    invalidateCLIModelCache(AIProvider::Codex);
    for (int i = 0; i < 2; ++i) {
        auto& form = forms_[i];
        form.shared = (i == 1) && store.sharesSettings();
        form.selected = store.configuration(feature(i)).provider;
        configureSettingsPopup(form.provider);
        if (form.provider.contextMenu.items.empty()) {
            if (i == 1) form.provider.addItem("Same as Describe an Extension", 1);
            for (int p = 0; p < 8; ++p)
                form.provider.addItem(providerInfo(static_cast<AIProvider>(p)).title, p + 1 + i);
        }
        form.provider.setValue(form.shared ? 1 : static_cast<int>(form.selected) + 1 + i);
        load(i, feature(i), store, false);
    }
    configureGlassCapsuleButton(revokeAllBtn_, "Revoke All");
    configureGlassCapsuleButton(disconnectAllBtn_, "Disconnect All");
    configureGlassCapsuleButton(copyInstructionsBtn_, "Copy AI Instructions");
    if (prefs) {
        allowPrivateCheck_.setChecked(prefs->aiAllowPrivate, true);
        allowScriptsCheck_.setChecked(prefs->aiAllowScripts, true);
    }
    loaded_ = true;
    checkboxesSnapped_ = false;
}

void AISettingsPane::close() {
    loaded_ = false;
    checkboxesSnapped_ = false;
    gatePolicy_.close();
    gatePolicy_.onCommit = {};
    copied_ = false;
    revokeButtons_.clear();
    revokeAllBtn_.blur();
    disconnectAllBtn_.blur();
    copyInstructionsBtn_.blur();
    for (auto& form : forms_) {
        ++form.fetchGen;
        form.provider.close();
        form.cliModel.close();
        form.thinking.close();
        form.actionBtn.blur();
        form.key.setText("");
        form.key.clearHistory();
        form.focus = 0;
        form.provider.onCommit = {};
    }
}

void AISettingsPane::tick(float dt, bool reducedMotion) {
    if (pollPendingModels() && onLayoutChanged) onLayoutChanged();
    const bool anim = !reducedMotion;
    for (auto& form : forms_) form.actionBtn.tick(dt, reducedMotion);
    revokeAllBtn_.tick(dt, reducedMotion);
    disconnectAllBtn_.tick(dt, reducedMotion);
    copyInstructionsBtn_.tick(dt, reducedMotion);
    for (auto& [_, btn] : revokeButtons_) btn.tick(dt, reducedMotion);
    gateEnabledCheck_.config.animate = anim;
    allowPrivateCheck_.config.animate = anim;
    allowScriptsCheck_.config.animate = anim;
    gateEnabledCheck_.tick(dt);
    allowPrivateCheck_.tick(dt);
    allowScriptsCheck_.tick(dt);
}

float AISettingsPane::preferredContentHeight(const AIGate& gate) const {
    float y = 20.f;
    for (int i = 0; i < 2; ++i) {
        const auto& form = forms_[i];
        y += 34.f; // Provider popup
        if (form.shared) {
            y += 10.f;
            continue;
        }
        const auto& info = providerInfo(form.selected);
        if (info.isCLI) {
            if (form.cliInstalled) {
                y += 34.f; // Model popup
                if (!form.levels.empty()) y += 34.f; // Thinking popup
                y += 40.f; // Connection status (2 lines) + spacing
            } else {
                y += 40.f; // Not installed message
                y += 36.f; // Check Again button + spacing
            }
        } else {
            y += 34.f; // Model ID
            if (info.editableEndpoint) y += 34.f; // API endpoint
            y += 32.f; // API key
            y += 44.f; // Save Provider button + section spacing
        }
    }
    y += 56.f; // AI access checkbox + 2-line caption
    if (gate.enabled() && !gate.running()) y += 16.f;
    y += 38.f; // New AI connections popup
    y += 28.f; // Private Browsing checkbox
    y += 56.f; // Page scripts checkbox + 2-line caption
    const float listH = gate.approved().empty()
        ? 26.f
        : std::min(120.f, 40.f * float(gate.approved().size()));
    y += listH + 12.f; // Approved AIs list
    y += 34.f; // Revoke All / Disconnect All / Copy AI Instructions buttons
    y += 34.f; // Footer caption (2 lines)
    y += 22.f; // Bottom padding (matches Swift pane == .ai bottomPad 22)
    return std::max(320.f, std::ceil(y));
}

void AISettingsPane::select(int index, int id, AIProviderStore& store) {
    auto& form = forms_[index];
    if (index == 1 && id == 1) {
        std::string error;
        if (!store.useSharedSettings(error)) {
            form.status = error;
            form.statusError = true;
            return;
        }
        form.shared = true;
        form.selected = store.configuration(AIFeature::NotifyMe).provider;
    } else {
        int p = id - 1 - index;
        if (p < 0 || p >= 8) return;
        form.selected = static_cast<AIProvider>(p);
        form.shared = false;
    }
    load(index, feature(index), store, true);
    if (onLayoutChanged) onLayoutChanged();
}

bool AISettingsPane::input(const InputEvent& e, const ElementContext& c, AIProviderStore& store,
                           AIGate& gate, BrowserSettingsStore& settingsStore) {
    if (!loaded_) reset(store, &settingsStore.data());
    syncCheckboxes(gate, settingsStore.data(), !checkboxesSnapped_);
    checkboxesSnapped_ = true;

    if (gatePolicy_.isOpen()) {
        gatePolicy_.input(e, c);
        return true;
    }
    for (auto& form : forms_) {
        for (auto* popup : {&form.provider, &form.cliModel, &form.thinking}) {
            if (popup->isOpen()) {
                popup->input(e, c);
                return true;
            }
        }
    }

    if (gatePolicy_.input(e, c)) return true;
    for (auto& form : forms_) {
        for (auto* popup : {&form.provider, &form.cliModel, &form.thinking}) {
            if (popup->frame.w > 0 && popup->input(e, c)) return true;
        }
    }

    // Bind callbacks & dispatch stateful native .glass capsule buttons (MouseDown capture -> MouseUp commit)
    revokeAllBtn_.config.onClick = [&] {
        gate.revokeAll();
        if (onLayoutChanged) onLayoutChanged();
    };
    disconnectAllBtn_.config.onClick = [&] {
        gate.disconnectAll();
    };
    copyInstructionsBtn_.config.onClick = [&] {
        setClipboardText(gate.instructions());
        copied_ = true;
        copyInstructionsBtn_.config.label = "Copied";
    };
    if (revokeAllBtn_.input(e)) return true;
    if (disconnectAllBtn_.input(e)) return true;
    if (copyInstructionsBtn_.input(e)) return true;

    for (auto& [key, btn] : revokeButtons_) {
        btn.config.onClick = [this, &gate, key] {
            gate.revoke(key);
            if (onLayoutChanged) onLayoutChanged();
        };
        if (btn.input(e)) return true;
    }

    for (int i = 0; i < 2; ++i) {
        auto& form = forms_[i];
        if (form.shared) continue;
        form.actionBtn.config.onClick = [this, i, &store] {
            auto& f = forms_[i];
            const auto& info = providerInfo(f.selected);
            if (info.isCLI) {
                invalidateCLIModelCache(f.selected);
                load(i, feature(i), store, true);
                if (!f.cliInstalled) {
                    f.status = std::string(info.title) + " is not installed.";
                    f.statusError = true;
                }
                if (onLayoutChanged) onLayoutChanged();
                return;
            }
            std::string error;
            bool ok = store.save(feature(i), {f.selected, f.model.text, f.endpoint.text}, f.key.text, error);
            f.status = ok ? "Saved" : error;
            f.statusError = !ok;
        };
        if (form.actionBtn.frame.w > 0 && form.actionBtn.input(e)) return true;
    }

    // Stateful Checkboxes (capture on MouseDown, fire on MouseUp inside)
    gateEnabledCheck_.onChange = [this, &gate](bool checked) {
        gate.setEnabled(checked);
        if (onLayoutChanged) onLayoutChanged();
    };
    allowPrivateCheck_.onChange = [&settingsStore](bool checked) {
        settingsStore.data().aiAllowPrivate = checked;
        settingsStore.save();
    };
    allowScriptsCheck_.onChange = [&settingsStore](bool checked) {
        settingsStore.data().aiAllowScripts = checked;
        settingsStore.save();
    };
    if (gateEnabledCheck_.input(e)) return true;
    if (allowPrivateCheck_.input(e)) return true;
    if (allowScriptsCheck_.input(e)) return true;

    if (approvedScroll_.input(e)) return true;

    Vec2 point{e.x, e.y};
    if (e.type == InputEvent::MouseDown) {
        for (auto& form : forms_) form.focus = 0;
        for (int i = 0; i < 2; ++i) {
            auto& form = forms_[i];
            if (form.shared) continue;
            for (auto [id, rect, field] : {std::tuple{1, form.modelRect, &form.model},
                                           std::tuple{2, form.endpointRect, &form.endpoint},
                                           std::tuple{3, form.keyRect, &form.key}}) {
                if (rect.w > 0 && rect.contains(point)) {
                    form.focus = id;
                    field->handleMouseDown(e.x, e.clickCount, e.shift, c.time);
                    return true;
                }
            }
        }
    }
    if (e.type == InputEvent::MouseMove) {
        for (auto& form : forms_) {
            if (form.focus == 1 && form.model.mouseSelecting) { form.model.handleMouseDrag(e.x, c.time); return true; }
            if (form.focus == 2 && form.endpoint.mouseSelecting) { form.endpoint.handleMouseDrag(e.x, c.time); return true; }
            if (form.focus == 3 && form.key.mouseSelecting) { form.key.handleMouseDrag(e.x, c.time); return true; }
        }
    }
    if (e.type == InputEvent::MouseUp || e.type == InputEvent::FocusLost || e.type == InputEvent::Cancel) {
        for (auto& form : forms_) {
            form.model.handleMouseUp();
            form.endpoint.handleMouseUp();
            form.key.handleMouseUp();
        }
    }
    if (e.type == InputEvent::KeyDown) {
        for (auto& form : forms_) {
            if (!form.focus) continue;
            auto* field = form.focus == 1 ? &form.model : form.focus == 2 ? &form.endpoint : &form.key;
            auto action = field->handleKey(e, c.time);
            if (action == TextEditAction::Submitted || action == TextEditAction::Cancelled) form.focus = 0;
            return true;
        }
    }
    return false;
}

void AISettingsPane::draw(const ElementContext& c, DrawList& out, Renderer& renderer,
                          const ThemeColors& tc, Rect pane, AIProviderStore& store,
                          AIGate& gate, BrowserSettingsStore& settingsStore) {
    const auto& prefs = settingsStore.data();
    if (!loaded_) reset(store, &prefs);
    if (pollPendingModels() && onLayoutChanged) onLayoutChanged();
    syncCheckboxes(gate, prefs, !checkboxesSnapped_);
    checkboxesSnapped_ = true;

    if (gate.approved().size() != lastApprovedCount_) {
        lastApprovedCount_ = gate.approved().size();
        if (onLayoutChanged) onLayoutChanged();
    }

    const float ctrl = pane.x + 348.f;
    const float labelX = ctrl - 12.f;
    const float w = std::min(296.f, pane.right() - ctrl - 24.f);
    const float maxCtrlW = std::max(120.f, pane.right() - ctrl - 24.f);
    float y = pane.y + 116.f;

    auto text = [&](const std::string& t, float x, float ty, Vec4 color, int align = 0,
                    float size = 13.f, FontWeight weight = FontWeight::Regular) {
        putTextCmd(c, out, t, x, ty, size, weight, color, align, 2);
    };
    auto labelAt = [&](const char* title, float top) {
        text(title, labelX, top + 12.f, tc.textPrimary, 2);
    };

    for (int i = 0; i < 2; ++i) {
        auto& form = forms_[i];
        const auto& info = providerInfo(form.selected);
        form.modelRect = form.endpointRect = form.keyRect = {};
        form.actionBtn.frame = {};
        form.cliModel.frame = {};
        form.thinking.frame = {};

        labelAt(i == 0 ? "Extension provider:" : "Notify Me provider:", y);
        form.provider.frame = {ctrl, y, settingsPopupContentWidth(form.provider, &renderer, 84.f, w), 24.f};
        form.provider.onCommit = [this, i, &store](int id) { select(i, id, store); };
        if (!form.provider.isOpen()) form.provider.draw(c, out, &renderer);
        y += 34.f;

        if (form.shared) {
            y += 10.f;
            continue;
        }

        if (info.isCLI) {
            if (form.cliInstalled) {
                labelAt("Model:", y);
                form.cliModel.frame = {ctrl, y, settingsPopupContentWidth(form.cliModel, &renderer, 84.f, w), 24.f};
                form.cliModel.onCommit = [this, i, &store](int id) {
                    auto& f = forms_[i];
                    if (id < 1 || id > int(f.models.size())) return;
                    const auto& opt = f.models[id - 1];
                    f.selectedBaseModel = opt.id;
                    std::string nextModel = opt.id;
                    std::string nextThinking = f.selectedThinking;
                    if (!cliUsesThinkingFlag(f.selected) && !opt.thinkingLevels.empty()) {
                        // Antigravity: keep current level when the new model supports it, else default.
                        std::string curBase, curLevel;
                        if (splitCLIThinkingSuffix(f.model.text, curBase, curLevel) &&
                            std::find(opt.thinkingLevels.begin(), opt.thinkingLevels.end(), curLevel) != opt.thinkingLevels.end()) {
                            nextModel = opt.id + "-" + curLevel;
                        } else {
                            const std::string fallback = !opt.defaultThinking.empty() ? opt.defaultThinking : opt.thinkingLevels.back();
                            nextModel = opt.id + "-" + fallback;
                        }
                        nextThinking.clear();
                    }
                    loadThinking(f, nextModel, nextThinking);
                    saveCLI(i, store);
                    if (onLayoutChanged) onLayoutChanged();
                };
                if (!form.cliModel.isOpen()) form.cliModel.draw(c, out, &renderer);
                y += 34.f;

                if (!form.levels.empty()) {
                    labelAt("Thinking:", y);
                    form.thinking.frame = {ctrl, y, settingsPopupContentWidth(form.thinking, &renderer, 84.f, w), 24.f};
                    form.thinking.onCommit = [this, i, &store](int id) {
                        auto& f = forms_[i];
                        if (id < 1 || id > int(f.levels.size())) return;
                        f.selectedThinking = f.levels[id - 1];
                        if (!cliUsesThinkingFlag(f.selected) && !f.selectedBaseModel.empty() && !f.selectedThinking.empty()) {
                            f.model.setText(f.selectedBaseModel + "-" + f.selectedThinking);
                        }
                        saveCLI(i, store);
                    };
                    if (!form.thinking.isOpen()) form.thinking.draw(c, out, &renderer);
                    y += 34.f;
                }

                labelAt("Connection:", y);
                text("sf:checkmark.circle.fill", ctrl + 7.f, y + 11.f, Vec4::hex(0x34c759), 1, 12.f, FontWeight::Semibold);
                const std::string connMsg = "Connected — uses your signed-in " + std::string(info.title) +
                                            " account with no API key.";
                auto lines = wrapLines(renderer, connMsg, 274.f, 12.f, FontWeight::Regular);
                float cy = y + 11.f;
                for (const auto& line : lines) {
                    text(line, ctrl + 20.f, cy, tc.textSecondary, 0, 12.f);
                    cy += 15.f;
                }
                y += std::max(32.f, 15.f * float(lines.size()) + 10.f);
            } else {
                labelAt("Connection:", y);
                text("sf:exclamationmark.circle.fill", ctrl + 7.f, y + 11.f, Vec4::hex(0xff9500), 1, 12.f, FontWeight::Semibold);
#ifdef __APPLE__
                const std::string missMsg = std::string(info.title) + " was not found on this Mac. Install it and click Check Again.";
#else
                const std::string missMsg = std::string(info.title) + " was not found on this system. Install it and click Check Again.";
#endif
                auto lines = wrapLines(renderer, missMsg, 274.f, 12.f, FontWeight::Regular);
                float cy = y + 11.f;
                for (const auto& line : lines) {
                    text(line, ctrl + 20.f, cy, tc.textSecondary, 0, 12.f);
                    cy += 15.f;
                }
                y += std::max(28.f, 15.f * float(lines.size()) + 8.f);

                form.actionBtn.config.label = "Check Again";
                form.actionBtn.frame = {ctrl, y, measureButtonWidth(renderer, "Check Again", 96.f), 24.f};
                form.actionBtn.draw(c, out);
                if (!form.status.empty()) {
                    text(form.status, form.actionBtn.frame.right() + 10.f, y + 12.f,
                         form.statusError ? Vec4::hex(0xff3b30) : tc.textSecondary, 0, 11.5f);
                }
                y += 38.f;
            }
            continue;
        }

        TextFieldConfig config;
        config.useGlassSurface = true;
        config.fontSize = 13.f;
        config.fontWeight = FontWeight::Regular;
        config.showClearButton = false;
        auto field = [&](const char* title, Rect& rect, TextEditState& editor, int id, const char* placeholder) {
            labelAt(title, y);
            rect = {ctrl, y, w, 24.f};
            auto editing = c;
            editing.pointerDown &= editor.mouseSelecting;
            drawTextField(editing, out, renderer, tc, rect, editor, placeholder, form.focus == id,
                          {}, -1, 7, -1, -1, 1, true, "", &config);
            y += 34.f;
        };
        field("Model ID:", form.modelRect, form.model, 1, "Model ID");
        if (info.editableEndpoint)
            field("API endpoint:", form.endpointRect, form.endpoint, 2, "Full chat completions URL");
        field("API key:", form.keyRect, form.key, 3, info.requiresKey ? "API key" : "API key (optional)");

        form.actionBtn.config.label = "Save Provider";
        form.actionBtn.frame = {ctrl, y, measureButtonWidth(renderer, "Save Provider", 108.f), 24.f};
        form.actionBtn.draw(c, out);
        if (!form.status.empty()) {
            text(form.status, form.actionBtn.frame.right() + 10.f, y + 12.f,
                 form.statusError ? Vec4::hex(0xff3b30) : tc.textSecondary, 0, 11.5f);
        }
        y += 44.f;
    }

    // AI access section
    const std::string appName = prefs.effectiveAppName();
    labelAt("AI access:", y);
    gateEnabledCheck_.frame = {ctrl, y, maxCtrlW, 20.f};
    gateEnabledCheck_.draw(c, out);
    auto accessCap = wrapLines(renderer,
        "Local AIs (Claude, Codex, Gemini, …) can open and use web pages through " + appName + "'s AI gate.",
        std::min(410.f, maxCtrlW - 20.f), 11.5f, FontWeight::Regular);
    float capY = y + 29.f;
    for (const auto& line : accessCap) {
        text(line, ctrl + 24.f, capY, tc.textSecondary, 0, 11.5f);
        capY += 14.f;
    }
    if (gate.enabled() && !gate.running()) {
        text("Local AI access is unavailable.", ctrl + 24.f, capY, Vec4::hex(0xff3b30), 0, 11.5f);
        capY += 14.f;
    }
    y = std::max(y + 54.f, capY + 6.f);

    // New AI connections popup
    labelAt("New AI connections:", y);
    if (gatePolicy_.contextMenu.items.empty()) {
        configureSettingsPopup(gatePolicy_);
        gatePolicy_.addItem("Ask for each new AI", 1);
        gatePolicy_.addItem("Only AIs I've approved", 2);
        gatePolicy_.addItem("Allow all AIs without asking", 3);
    }
    gatePolicy_.frame = {ctrl, y, settingsPopupContentWidth(gatePolicy_, &renderer, 120.f, maxCtrlW), 24.f};
    gatePolicy_.setValue(int(gate.policy()) + 1);
    gatePolicy_.onCommit = [&gate](int id) {
        if (id >= 1 && id <= 3) gate.setPolicy(static_cast<AIGate::Policy>(id - 1));
    };
    if (!gatePolicy_.isOpen()) gatePolicy_.draw(c, out, &renderer);
    y += 36.f;

    // Private Browsing checkbox
    labelAt("Private Browsing:", y);
    allowPrivateCheck_.frame = {ctrl, y, maxCtrlW, 20.f};
    allowPrivateCheck_.draw(c, out);
    y += 28.f;

    // Page scripts checkbox + caption
    labelAt("Page scripts:", y);
    allowScriptsCheck_.frame = {ctrl, y, maxCtrlW, 20.f};
    allowScriptsCheck_.draw(c, out);
    auto scriptCap = wrapLines(renderer,
        "Passwords, payment card fields, saved logins and extension data are never shared with AIs.",
        std::min(410.f, maxCtrlW - 20.f), 11.5f, FontWeight::Regular);
    capY = y + 29.f;
    for (const auto& line : scriptCap) {
        text(line, ctrl + 24.f, capY, tc.textSecondary, 0, 11.5f);
        capY += 14.f;
    }
    y = std::max(y + 52.f, capY + 6.f);

    // Approved AIs list
    labelAt("Approved AIs:", y);
    const auto& clients = gate.approved();
    const float desiredH = clients.empty() ? 24.f : std::min(120.f, 40.f * float(clients.size()));
    const float availH = std::max(24.f, pane.bottom() - y - 90.f);
    const float listH = std::min(desiredH, availH);
    approvedScroll_.frame = {ctrl, y, maxCtrlW, listH};
    approvedScroll_.contentSize = {approvedScroll_.frame.w, std::max(24.f, 40.f * float(clients.size()))};
    approvedScroll_.showsIndicators = true;

    // Prune stale revoke buttons
    std::erase_if(revokeButtons_, [&](const auto& entry) {
        return std::none_of(clients.begin(), clients.end(),
                            [&](const auto& cl) { return cl.key == entry.first; });
    });
    for (auto& [k, btn] : revokeButtons_) btn.frame = {};

    approvedScroll_.content = [&](const ElementContext&, DrawList&, Rect body, ControlState) {
        float row = body.y;
        if (clients.empty()) {
            const std::string emptyMsg = gate.connectedCount()
                ? "None saved (" + std::to_string(gate.connectedCount()) + " connected for this session)"
                : "None yet";
            text(emptyMsg, body.x, row + 12.f, tc.textSecondary);
            return;
        }
        const float revokeW = measureButtonWidth(renderer, "Revoke", 68.f);
        for (const auto& client : clients) {
            auto detail = std::filesystem::path(client.executable).filename().string();
            if (!client.app.empty()) detail += " in " + client.app;
            detail += formatRelativeUsed(client.lastUsed);
            if (gate.connected(client.key)) detail += " · connected";
            auto& btn = revokeButtons_[client.key];
            configureGlassCapsuleButton(btn, "Revoke");
            btn.frame = {body.right() - revokeW - 4.f, row + 5.f, revokeW, 24.f};
            putTextCmd(c, out, client.name, body.x, row + 12.f, 13.f, FontWeight::Medium, tc.textPrimary, 0, 2,
                       {body.x, row, std::max(0.f, btn.frame.x - body.x - 8.f), 20.f});
            putTextCmd(c, out, detail, body.x, row + 27.f, 11.f, FontWeight::Regular, tc.textSecondary, 0, 2,
                       {body.x, row + 15.f, std::max(0.f, btn.frame.x - body.x - 8.f), 20.f});
            btn.draw(c, out, {approvedScroll_.frame.x, approvedScroll_.frame.y,
                              approvedScroll_.frame.w, approvedScroll_.frame.h});
            row += 40.f;
        }
    };
    approvedScroll_.draw(c, out);
    approvedScroll_.content = {};
    y += listH + 12.f;

    // Action PushButtons: Revoke All, Disconnect All, Copy AI Instructions
    const float wRevoke = measureButtonWidth(renderer, "Revoke All", 84.f);
    const float wDisconnect = measureButtonWidth(renderer, "Disconnect All", 110.f);
    const std::string copyLabel = copied_ ? "Copied" : "Copy AI Instructions";
    const float wCopy = measureButtonWidth(renderer, copyLabel, 142.f);
    revokeAllBtn_.frame = {ctrl, y, wRevoke, 24.f};
    disconnectAllBtn_.frame = {revokeAllBtn_.frame.right() + 8.f, y, wDisconnect, 24.f};
    copyInstructionsBtn_.config.label = copyLabel;
    copyInstructionsBtn_.frame = {disconnectAllBtn_.frame.right() + 8.f, y, wCopy, 24.f};
    revokeAllBtn_.draw(c, out);
    disconnectAllBtn_.draw(c, out);
    copyInstructionsBtn_.draw(c, out);
    y += 34.f;

    // Footer caption (exact Swift line 1252)
    auto footerLines = wrapLines(renderer,
        "Use Copy AI Instructions to connect an assistant. You can revoke access at any time.",
        365.f, 11.5f, FontWeight::Regular);
    for (const auto& line : footerLines) {
        text(line, ctrl, y + 6.f, tc.textSecondary, 0, 11.5f);
        y += 15.f;
    }

    // Open popups draw last (top Z-order)
    if (gatePolicy_.isOpen()) gatePolicy_.draw(c, out, &renderer);
    for (auto& form : forms_) {
        for (auto* popup : {&form.provider, &form.cliModel, &form.thinking}) {
            if (popup->isOpen()) popup->draw(c, out, &renderer);
        }
    }
}

} // namespace safarium
