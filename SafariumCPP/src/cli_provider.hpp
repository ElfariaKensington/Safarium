#pragma once
#include "ai_provider.hpp"
#include <atomic>
#include <filesystem>
#include <thread>

namespace safarium {
struct CLIModelOption {
    std::string id,title;
    std::vector<std::string> thinkingLevels;
    std::string defaultThinking;
};
bool cliUsesThinkingFlag(AIProvider);
std::string cliThinkingTitle(const std::string& level);
bool splitCLIThinkingSuffix(const std::string& id,std::string& base,std::string& level);
std::vector<CLIModelOption> groupCLIThinkingVariants(const std::vector<CLIModelOption>& options);
std::vector<CLIModelOption> parseAntigravityModelsOutput(const std::string& text);
bool isValidCLIModelSelection(AIProvider provider,const std::string& model,const std::string& thinking,
                              const std::vector<CLIModelOption>& options);
std::filesystem::path cliExecutable(AIProvider);
std::vector<CLIModelOption> cliModels(AIProvider,bool refresh=false);
void fetchCLIModelsAsync(AIProvider,std::function<void(std::vector<CLIModelOption>)> done);
void invalidateCLIModelCache(AIProvider);
std::vector<std::string> cliArgumentsFor(const AIProviderConfiguration&,std::string input,std::string instructions,
                                         bool notificationSetup,const std::string& codexOutputPath={});
std::string formatCLIError(AIProvider,const std::string& stderrText,const std::string& stdoutText,int exitCode);

// Text-only provider subprocess. Owns the process lifetime and bounds the
// captured output. It never gives an agent access to browser or OS actions.
class CLIExecution {
public:
    using Done=std::function<void(std::string,std::string)>;
    CLIExecution(AIProviderConfiguration,std::string input,std::string instructions,int seconds,Done,
                 bool notificationSetup=false);
    ~CLIExecution();
    void cancel();
private:
    std::shared_ptr<std::atomic_bool> cancelled_;
    std::thread worker_;
};
} // namespace safarium
