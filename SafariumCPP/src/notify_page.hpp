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
std::string notifyAIDisplayName(const NotifyAIDestination&);
void analyzeNotificationAI(WebTab&,std::string url,std::string prompt,const AIProviderStore&,
                           std::shared_ptr<NotifyAIRequest>,NotifyAnalysisCallback);
double notificationTime();

class NotifyService {
public:
    using PermissionResult = std::function<void(lg::NotificationPermission, std::string)>;
    using PermissionAction = std::function<void(PermissionResult)>;
private:
    struct ClockRead {
        bool finished = false;
        std::optional<NotifySample> sample;
    };
    std::shared_ptr<ClockRead> clockRead_;
    std::unique_ptr<WebTab> tab_;
    std::optional<NotifyRun> run_;
    std::optional<NotifyCheckResult> result_;
    std::optional<NotifySample> lastSample_;
    std::shared_ptr<AICompletion> aiRequest_;
    std::string url_, previous_, failureReason_;
    double nextPoll_ = 0, deadline_ = 0, retryAfter_ = 0;
    int sampleCount_ = 0;
    bool loading_ = true, pending_ = false, aiPageReady_ = false;
    struct NativePermission {
        lg::NotificationPermission value = lg::NotificationPermission::NotDetermined;
        PermissionAction query, request;
        PermissionResult onResolved;
        bool pending = false, requestIfNeeded = false;
        std::string error;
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
    // Return a loaded document and its exact URL for an isolated-world read.
    std::function<WebTab*(const std::string&, std::string&)> findOpenClock;
    std::function<bool(const NotifyMeTask&,const std::string&)> deliver;
    void enableNativeNotifications(PermissionAction query = lg::queryNotificationPermission,
                                   PermissionAction request = lg::requestNotificationPermission);
    void refreshNotificationPermission(bool requestIfNeeded);
    bool deliveryAvailable() const;
    std::string permissionError() const;
    bool isBusy() const { return run_.has_value() || deliveryAttempt_ != nullptr; }
    void tick(double now);
    void stop();
};
} // namespace safarium
