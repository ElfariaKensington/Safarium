#pragma once
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace safarium {
// Authenticated local transport only. The command surface is defined separately
// by AIGate, which accepts only its explicit metadata operations.
struct AIGatePeer {
    uint64_t pid=0;
    std::string executable,app;
};
struct AIGateResponse {
    int status=200;
    std::string body;
    bool json=false;
};
struct AIGateRequest {
    std::string command,name,token;
    bool json=false;
    AIGatePeer peer;
    std::mutex mutex;
    std::condition_variable changed;
    std::optional<AIGateResponse> response;
    void reply(AIGateResponse);
};
std::filesystem::path aiGateDirectory();
std::filesystem::path aiClientExecutable();
std::string aiGateToken();
std::optional<AIGateResponse> aiLocalRequest(const std::string& endpoint,const std::string& command,
                                             const std::string& name,const std::string& token,bool json);
class AIGateServer {
public:
    AIGateServer();
    ~AIGateServer();
    void setOnRequest(std::function<void()> cb) { onRequest_ = std::move(cb); }
    bool start();
    void stop();
    bool running() const;
    std::shared_ptr<AIGateRequest> take();
    std::string endpoint() const;
    std::filesystem::path discoveryFile() const;
private:
    struct State;
    std::shared_ptr<State> state_;
    std::function<void()> onRequest_;
    std::thread worker_;
};
} // namespace safarium
