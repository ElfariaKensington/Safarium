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
        // Editing an existing AI alert with the same prompt reuses its summary and baseline
        // evidence without re-analyzing the page, only asking for consent if the AI provider changed.
        if (const auto& editing = notifyPanel_.editingTask();
            editing && editing->prompt == prompt && editing->isValid() && editing->aiDestination) {
            auto destination = configuredNotifyAI(profile_->aiProviders);
            if (!destination) {
                notifyPanel_.resolveError(generation,
                    "Without an AI provider, describe text in quotes (“Sold out” disappears), a number (price drops below 50), or a change (this page changes). Set up AI in Settings for anything else.");
                return;
            }
            if (*destination == *editing->aiDestination) {
                notifyPanel_.resolveExistingAI(generation, *destination);
                return;
            }
            const auto host = BrowserSettingsStore::extractHost(url);
            lg::AlertOptions alert;
            alert.headline="Allow AI to check this alert?";
            alert.informativeText="This alert requires AI to interpret the page. Each scheduled check will send your alert description and relevant page text from "+
                (host.empty() ? std::string("this website") : host)+" to "+notifyAIDisplayName(*destination)+".";
            alert.actions={{1,"Allow",lg::AlertActionRole::Default},{2,"Don’t Allow",lg::AlertActionRole::Cancel}};
            extensionManagementAlert_.present(std::move(alert),[this,id,generation,rev,destination](lg::AlertResult approval){
                int index=findTabIndexBySlotId(id);
                if(!notifyPanel_.isOpen()||notifyPanel_.analysisGeneration()!=generation||index!=bar_.selected||
                   index<0||!webTabs_[index].tab||webTabs_[index].navigationRevision!=rev)return;
                if(approval.kind!=lg::AlertResultKind::Action||approval.actionID!=1){
                    notifyPanel_.resolveError(generation,"AI checking was cancelled.");
                    return;
                }
                if(configuredNotifyAI(profile_->aiProviders)!=destination){
                    notifyPanel_.resolveError(generation,"The AI provider changed. Edit this alert to approve the new provider.");
                    return;
                }
                notifyPanel_.resolveExistingAI(generation,*destination);
            });
            return;
        }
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
        analyzeNotification(*webTabs_[idx].tab,url,prompt,
            [this,id,generation,rev,url,prompt,finish](std::optional<NotifyAnalysis> result,std::string error) {
                auto destination=configuredNotifyAI(profile_->aiProviders);
                // Keep automation-capable alerts local; only delegate to AI when local planning cannot handle the request.
                if(result||!destination){finish(std::move(result),std::move(error));return;}
                int index=findTabIndexBySlotId(id);
                if(!notifyPanel_.isOpen()||notifyPanel_.analysisGeneration()!=generation||index!=bar_.selected||
                   index<0||webTabs_[index].navigationRevision!=rev){return;}
                const auto host = BrowserSettingsStore::extractHost(url);
                lg::AlertOptions alert;
                alert.headline="Allow AI to check this alert?";
                alert.informativeText="This alert requires AI to interpret the page. Each scheduled check will send your alert description and relevant page text from "+
                    (host.empty() ? std::string("this website") : host)+" to "+notifyAIDisplayName(*destination)+".";
                alert.actions={{1,"Allow",lg::AlertActionRole::Default},{2,"Don’t Allow",lg::AlertActionRole::Cancel}};
                extensionManagementAlert_.present(std::move(alert),[this,id,generation,rev,url,prompt,finish,destination](lg::AlertResult approval){
                    int index=findTabIndexBySlotId(id);
                    if(!notifyPanel_.isOpen()||notifyPanel_.analysisGeneration()!=generation||index!=bar_.selected||
                       index<0||!webTabs_[index].tab||webTabs_[index].navigationRevision!=rev)return;
                    if(approval.kind!=lg::AlertResultKind::Action||approval.actionID!=1){finish({},"AI checking was cancelled.");return;}
                    if(configuredNotifyAI(profile_->aiProviders)!=destination){finish({},"The AI provider changed. Edit this alert to approve the new provider.");return;}
                    notifyAIRequest_=std::make_shared<NotifyAIRequest>();
                    analyzeNotificationAI(*webTabs_[index].tab,url,prompt,profile_->aiProviders,notifyAIRequest_,finish);
                });
            });
    };
}

void SafariumApp::showNotifyMe(const NotifyMeTask* task) {
    int idx = bar_.selected;
    if (privateMode_ || idx < 0 || idx >= int(webTabs_.size()) || idx >= int(bar_.tabs.size()) ||
        notifyPanel_.isOpen() || !webTabs_[idx].tab || !isNotifyPageURL(bar_.tabs[idx].address)) return;
    const auto url = bar_.tabs[idx].address;
    if (task && url != task->url) return;
    dismissPopovers();
    notifySlot_ = webTabs_[idx].slotId;
    if (task) notifyPanel_.openEditing(*task,profile_->notifications.store,notificationTime());
    else notifyPanel_.open(url,profile_->notifications.store,notificationTime());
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
    if (lastNotifyHeight_ != notifyBanner_.height()) {
        lastNotifyHeight_ = notifyBanner_.height();
        resizeWebTabs();
    }
}
} // namespace safarium
