#pragma once
#include "ai_provider.hpp"
#include <atomic>
#include <filesystem>
#include <thread>

namespace safarium {
struct CLIModelOption {
    std::string id,title;
    std::vector<std::string> thinkingLevels;
};
std::filesystem::path cliExecutable(AIProvider);
std::vector<CLIModelOption> cliModels(AIProvider);

// Text-only provider subprocess. Owns the process lifetime and bounds the
// captured output. It never gives an agent access to browser or OS actions.
class CLIExecution {
public:
    using Done=std::function<void(std::string,std::string)>;
    CLIExecution(AIProviderConfiguration,std::string input,std::string instructions,int seconds,Done);
    ~CLIExecution();
    void cancel();
private:
    std::shared_ptr<std::atomic_bool> cancelled_;
    std::thread worker_;
};
} // namespace safarium
