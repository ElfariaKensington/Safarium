#pragma once
#include "ai_provider.hpp"
#include "browser_settings.hpp"
#include "cli_provider.hpp"
#include "ai_gate.hpp"
#include "settings_ui_state.hpp"
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace safarium {

class AISettingsPane {
public:
    std::function<void()> onLayoutChanged;

    void reset(AIProviderStore&, const BrowserSettingsData* prefs = nullptr);
    void close();
    void tick(float dt, bool reducedMotion);
    bool isAnimating() const {
        if (gateEnabledCheck_.isAnimating() || allowPrivateCheck_.isAnimating() ||
            allowScriptsCheck_.isAnimating() || fetchInbox_->inFlight.load() > 0)
            return true;
        if (revokeAllBtn_.needsAnimation() || disconnectAllBtn_.needsAnimation() ||
            copyInstructionsBtn_.needsAnimation())
            return true;
        for (const auto& form : forms_)
            if (form.actionBtn.needsAnimation()) return true;
        for (const auto& [_, btn] : revokeButtons_)
            if (btn.needsAnimation()) return true;
        return false;
    }
    float preferredContentHeight(const AIGate&) const;
    bool input(const lg::InputEvent&, const lg::ElementContext&, AIProviderStore&, AIGate&, BrowserSettingsStore&);
    void draw(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, const lg::ThemeColors&, lg::Rect,
              AIProviderStore&, AIGate&, BrowserSettingsStore&);

private:
    struct Form {
        lg::PopUpButton provider, cliModel, thinking;
        lg::GlassButton actionBtn;
        std::vector<CLIModelOption> models;
        std::vector<std::string> levels;
        std::string selectedBaseModel;
        std::string selectedThinking;
        lg::TextEditState model, endpoint, key;
        lg::Rect modelRect, endpointRect, keyRect;
        AIProvider selected = AIProvider::OpenAI;
        std::string status;
        bool statusError = false;
        bool shared = false;
        bool cliInstalled = false;
        int focus = 0;
        uint64_t fetchGen = 0;
    };

    struct ModelFetchInbox {
        std::mutex mu;
        std::atomic<int> inFlight{0};
        std::array<std::vector<CLIModelOption>, 2> pending;
        std::array<uint64_t, 2> pendingGen{};
        std::array<bool, 2> hasPending{};
    };

    std::array<Form, 2> forms_;
    std::shared_ptr<ModelFetchInbox> fetchInbox_ = std::make_shared<ModelFetchInbox>();
    bool loaded_ = false;
    bool checkboxesSnapped_ = false;
    lg::Checkbox gateEnabledCheck_, allowPrivateCheck_, allowScriptsCheck_;
    lg::PopUpButton gatePolicy_;
    lg::ScrollView approvedScroll_;
    lg::GlassButton revokeAllBtn_, disconnectAllBtn_, copyInstructionsBtn_;
    std::unordered_map<std::string, lg::GlassButton> revokeButtons_;
    size_t lastApprovedCount_ = 0;
    bool copied_ = false;

    void load(int formIndex, AIFeature, AIProviderStore&, bool autoSaveCLI = false);
    void applyCLIModels(Form&, const std::string& savedModel, const std::string& savedThinking,
                        std::vector<CLIModelOption> models);
    bool pollPendingModels();
    void select(int form, int id, AIProviderStore&);
    void loadThinking(Form&, const std::string& savedModel, const std::string& savedThinking);
    void saveCLI(int, AIProviderStore&);
    void syncCheckboxes(const AIGate&, const BrowserSettingsData&, bool snap);
};

} // namespace safarium
