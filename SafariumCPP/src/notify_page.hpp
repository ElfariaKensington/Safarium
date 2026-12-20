#pragma once
#include "browsing_stores.hpp"
#include "web_engine.hpp"
#include "platform.hpp"
#include "ai_provider.hpp"
#include <functional>

namespace safarium {
struct NotifyAnalysis {
    NotifyPlan plan;
    NotifyTarget target;
    NotifySample sample;
    std::optional<NotifyAIDestination> destination;
    std::vector<std::string> evidence;
};
using NotifyAnalysisCallback = std::function<void(std::optional<NotifyAnalysis>,std::string)>;
void analyzeNotification(WebTab& tab, std::string url, std::string prompt, NotifyAnalysisCallback done);
struct NotifyAIRequest { std::shared_ptr<AICompletion> completion; };
std::optional<NotifyAIDestination> configuredNotifyAI(const AIProviderStore&);
void analyzeNotificationAI(WebTab&,std::string url,std::string prompt,const AIProviderStore&,
                           std::shared_ptr<NotifyAIRequest>,NotifyAnalysisCallback);
double notificationTime();

class NotifyService {
    std::unique_ptr<WebTab> tab_;
    std::optional<NotifyRun> run_;
    std::optional<NotifyCheckResult> result_;
    std::shared_ptr<AICompletion> aiRequest_;
    std::string url_, previous_;
    double nextPoll_ = 0, deadline_ = 0, retryAfter_ = 0;
    bool loading_ = true, pending_ = false;
    struct NativePermission {
        lg::NotificationPermission value = lg::NotificationPermission::NotDetermined;
        bool pending = false;
    };
    struct DeliveryAttempt {
        std::optional<bool> result;
        std::string postedID;
        bool cancelled = false;
    };
    std::shared_ptr<NativePermission> nativePermission_;
    std::shared_ptr<DeliveryAttempt> deliveryAttempt_;
    void close();
    void deliverNative(const NotifyMeTask&, const std::string&);
    void completeRun(bool sent, double now);
public:
    ~NotifyService() { stop(); }
    NotifyMeStore store;
    std::function<bool(const NotifyMeTask&,const std::string&)> deliver;
    void enableNativeNotifications();
    void refreshNotificationPermission(bool requestIfNeeded);
    bool deliveryAvailable() const;
    void tick(double now);
    void stop();
};
} // namespace safarium
