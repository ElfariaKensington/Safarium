#include "safarium_app.hpp"

namespace safarium {

lg::Rect SafariumApp::notifyBounds() const {
    auto cb = contentBounds();
    const float top = (findBarOpen_ || findBarHiding_) ? findBarRect().bottom() : describedBannerBounds().bottom();
    return {cb.x,top,cb.w,webFullscreen_ ? 0.f : notifyBanner_.height()};
}

void SafariumApp::configureNotifications() {
    notifyBanner_.onEdit = [this](const NotifyMeTask& task) { showNotifyMe(&task); };
    notifyPanel_.onDismiss = [this] {
        int idx = bar_.selected;
        if (idx >= 0 && idx < int(webTabs_.size()) && webTabs_[idx].tab &&
            !activeTabIsStartPage() && !activeTabIsHistoryPage()) {
            webTabs_[idx].tab->setFocus(true);
        }
    };
    notifyPanel_.onSaved = [this](const NotifyMeTask& task) {
        notifyBanner_.update(task.url,profile_->notifications.store);
        notifyBanner_.select(task.id);
        profile_->notifications.refreshNotificationPermission(true);
    };
    notifyPanel_.onAnalyze = [this](std::string prompt) {
        auto id = notifySlot_;
        auto generation = notifyPanel_.analysisGeneration();
        int idx = findTabIndexBySlotId(id);
        if (idx < 0 || idx != bar_.selected || !webTabs_[idx].tab || webTabs_[idx].isLoading ||
            webTabs_[idx].url != notifyPanel_.url()) {
            notifyPanel_.resolveError(generation,"Safari couldn’t read this page. Wait for it to load and try again.");
            return;
        }
        auto rev = webTabs_[idx].navigationRevision;
        auto url=notifyPanel_.url();
        auto finish=[this,id,generation,rev](std::optional<NotifyAnalysis> result,std::string error) {
            int index=findTabIndexBySlotId(id);
            if(!notifyPanel_.isOpen()||notifyPanel_.analysisGeneration()!=generation)return;
            if(index<0||index!=bar_.selected||webTabs_[index].navigationRevision!=rev||
                webTabs_[index].isLoading||webTabs_[index].url!=notifyPanel_.url()) {
                notifyPanel_.resolveError(generation,"This page changed during setup. Return to the page and try again.");
            }else if(result&&result->destination) {
                notifyPanel_.resolveReview(generation,result->plan.summary,*result->destination,std::move(result->evidence));
            }else if(result)notifyPanel_.resolve(generation,result->plan,result->target,result->sample);
            else notifyPanel_.resolveError(generation,std::move(error));
        };
        // Preview only on device. Choosing AI is the sole path to a provider request.
        analyzeNotification(*webTabs_[idx].tab, url, prompt,
            [this,id,generation,rev,url,prompt,finish](std::optional<NotifyAnalysis> local, std::string) {
                if (!notifyPanel_.isOpen() || notifyPanel_.analysisGeneration() != generation) return;
                const int index = findTabIndexBySlotId(id);
                if (index < 0 || index != bar_.selected || webTabs_[index].navigationRevision != rev ||
                    !webTabs_[index].tab || webTabs_[index].isLoading || webTabs_[index].url != url) {
                    finish({}, "The page changed during setup. Try again.");
                    return;
                }
                if (local && !local->plan.isExact) local.reset();
                const auto destination = configuredNotifyAI(profile_->aiProviders);
                const auto summary = local ? local->plan.summary : std::string{};
                notifyPanel_.offerMethods(summary, destination ? notifyAIDisplayName(*destination) : "",
                    [this,id,generation,rev,url,prompt,finish,destination,local=std::move(local)](NotifyPanel::Method method) {
                        if (!notifyPanel_.isOpen() || notifyPanel_.analysisGeneration() != generation) return;
                        const int i = findTabIndexBySlotId(id);
                        if (i < 0 || i != bar_.selected || !webTabs_[i].tab || webTabs_[i].isLoading ||
                            webTabs_[i].navigationRevision != rev || webTabs_[i].url != url) {
                            finish({}, "The page changed during setup. Try again.");
                            return;
                        }
                        if (method == NotifyPanel::Method::Local) {
                            finish(local, "This page has no exact local rule.");
                            return;
                        }
                        if (!destination || configuredNotifyAI(profile_->aiProviders) != destination) {
                            finish({}, "The AI provider changed. Choose a provider again.");
                            return;
                        }
                        notifyAIRequest_ = std::make_shared<NotifyAIRequest>();
                        analyzeNotificationAI(*webTabs_[i].tab, url, prompt, profile_->aiProviders, notifyAIRequest_, finish);
                    });
            });
    };
}

void SafariumApp::showNotifyMe(const NotifyMeTask* task) {
    int idx = bar_.selected;
    if (privateMode_ || idx < 0 || idx >= int(webTabs_.size()) || idx >= int(bar_.tabs.size()) ||
        notifyPanel_.isOpen() || !webTabs_[idx].tab || !isNotifyPageURL(bar_.tabs[idx].address)) return;
    const auto url = bar_.tabs[idx].address;
    auto& store = profile_->notifications.store;
    // A page can still have multiple alerts from older versions. The page
    // menu edits the first one, while the banner edits the selected one.
    auto tasks = store.tasksForURL(url);
    if (!task && !tasks.empty()) task = &tasks.front();
    if (task && !sameNotifyPage(url, task->url)) return;
    dismissPopovers();
    notifySlot_ = webTabs_[idx].slotId;
    if (task) {
        notifyBanner_.update(url, store);
        notifyBanner_.select(task->id);
        auto editing = *task;
        editing.url = url; // Analysis must read the exact current document, including its query.
        notifyPanel_.openEditing(editing,store,notificationTime());
    } else notifyPanel_.open(url,store,notificationTime());
}

void SafariumApp::updateNotifications() {
    if (privateMode_) return;
    const double now = notificationTime();
    auto& service = profile_->notifications;
    if (primaryWindow_ && !profile_->nativeLifecycle) service.tick(now);
    int idx = bar_.selected;
    const auto url = idx < 0 || idx >= int(bar_.tabs.size()) ? std::string{} : bar_.tabs[idx].address;
    if (notifyPanel_.isOpen()) {
        if (idx < 0 || findTabIndexBySlotId(notifySlot_) != idx || notifyPanel_.url() != url) notifyPanel_.dismiss(false);
        else notifyPanel_.tick(now);
    }
    if(!notifyPanel_.isOpen()&&notifyAIRequest_) {
        if(notifyAIRequest_->completion)notifyAIRequest_->completion->cancel();
        notifyAIRequest_.reset();
    }
    syncNotifyBanner();
    if (lastNotifyHeight_ != notifyBanner_.height()) {
        lastNotifyHeight_ = notifyBanner_.height();
        resizeWebTabs();
    }
}

void SafariumApp::syncNotifyBanner() {
    if (privateMode_) return;
    auto& service = profile_->notifications;
    const int idx = bar_.selected;
    const auto url = idx < 0 || idx >= int(bar_.tabs.size()) ? std::string{} : bar_.tabs[idx].address;
    notifyBanner_.deliveryAvailable = service.deliveryAvailable();
    notifyBanner_.update(url,service.store);
    if (const auto* task = notifyBanner_.currentTask()) {
        const bool needsApproval = task->aiDestination &&
            configuredNotifyAI(profile_->aiProviders) != task->aiDestination;
        notifyBanner_.alertError = needsApproval
            ? "The AI provider changed. Edit this alert to approve the new provider."
            : service.permissionError();
    } else {
        notifyBanner_.alertError.clear();
    }
}
} // namespace safarium
