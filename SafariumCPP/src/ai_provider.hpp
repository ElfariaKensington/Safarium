#pragma once
#include "described_extension.hpp"
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace safarium {

enum class AIFeature { DescribedExtension, NotifyMe, Reader };
enum class AIProvider { Antigravity, ClaudeCode, Codex, OpenAI, Claude, Gemini, Compatible, Local };

struct AIProviderInfo {
    const char* id;
    const char* title;
    const char* endpoint;
    bool isCLI, editableEndpoint, requiresKey;
};
const AIProviderInfo& providerInfo(AIProvider provider);
struct AIProviderConfiguration {
    AIProvider provider = AIProvider::OpenAI;
    std::string model, endpoint, thinking;
};

class AIProviderStore {
public:
    AIProviderStore();
    AIProviderConfiguration configuration(AIFeature) const;
    AIProviderConfiguration configuration(AIFeature, AIProvider) const;
    bool sharesSettings() const;
    bool useSharedSettings(std::string& error);
    bool save(AIFeature, AIProviderConfiguration, const std::string& key, std::string& error);
    std::optional<std::string> credential(AIFeature, AIProvider, std::string& error) const;
    static bool validateEndpoint(AIProvider, const std::string&);
private:
    std::string path_;
    Json values_;
    bool persist(Json next, std::string& error);
};

class AICompletion {
public:
    using Callback = std::function<void(std::string result, std::string error)>;
    static std::shared_ptr<AICompletion> start(const AIProviderStore&, AIFeature, std::string input,
                                               std::string instructions, Callback, int timeoutSeconds = 90);
    ~AICompletion();
    void cancel();
private:
    struct State;
    explicit AICompletion(std::shared_ptr<State> state):state_(std::move(state)){}
    std::shared_ptr<State> state_;
};

std::string describedExtensionInput(std::string description, std::optional<std::string> host,
                                    const std::optional<DescribedExtension>& previous = {});
std::string_view describedExtensionInstructions();
} // namespace safarium
