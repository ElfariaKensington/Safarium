#pragma once

#include <memory>
#include <string>

namespace safarium {
class AICompletion;
class AIProviderStore;
struct Json;
class WebTab;

// One main-frame document in one tab. The tab and its Reader session move
// together when a window is detached. Callbacks never retain the window.
class ReaderSession : public std::enable_shared_from_this<ReaderSession> {
public:
    ReaderSession(WebTab& tab, std::shared_ptr<AIProviderStore> providers);
    void open(std::string url, std::string script);
    void update(const std::string& script);
    void close(bool reducedMotion);
    bool failed() const { return failed_; }
    bool opened() const { return opened_; }
    int context() const { return context_; }

private:
    void watch();
    void handleAction(const Json& action);
    void finish(int id, std::string answer, bool failed);

    WebTab& tab_;
    std::shared_ptr<AIProviderStore> providers_;
    std::shared_ptr<AICompletion> completion_;
    std::string pendingUpdates_;
    int context_ = 0, serial_ = 0;
    bool failed_ = false, opened_ = false;
};
} // namespace safarium
