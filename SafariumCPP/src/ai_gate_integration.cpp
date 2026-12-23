#include "safarium_app.hpp"
#include <algorithm>
#include <limits>

namespace safarium {
using namespace lg;

void SafariumApp::tickAIGate() {
    if(!profile_->nativeLifecycle||auxiliaryWindow_!=AuxiliaryWindow::None||!profile_->aiGate->running())return;
    const auto& windows=profile_->browserWindows;
    auto visible=[](SafariumApp* app){return app&&app->auxiliaryWindow_==AuxiliaryWindow::None&&!app->privateMode_&&!app->privateLocked_;};
    SafariumApp* host=profile_->activeBrowserWindow;
    // Source asks a visible, unlocked window. A private window can never
    // authorize the external metadata channel.
    if(!visible(host)){
        auto it=std::find_if(windows.begin(),windows.end(),visible);
        host=it==windows.end()?nullptr:*it;
    }
    if(host!=this&&host)return;
    if(!host&&!windows.empty()&&windows.front()!=this)return;
    auto& gate=*profile_->aiGate;
    if(profile_->aiGateSessionLocked||profile_->aiGateSleeping||!host){gate.tick({},{});return;}
    auto list=[this,visible] {
        std::vector<AIGate::WindowMetadata> metadata;
        auto append=[&](SafariumApp* app) {
            if(!visible(app))return;
            AIGate::WindowMetadata window;
            window.key=reinterpret_cast<uintptr_t>(app);window.front=profile_->activeBrowserWindow==app;
            for(size_t i=0;i<app->bar_.tabs.size();++i) {
                const auto& tab=app->bar_.tabs[i];
                AIGate::TabMetadata entry;
                entry.key=i<app->webTabs_.size()&&app->webTabs_[i].slotId?app->webTabs_[i].slotId:std::numeric_limits<uint64_t>::max()-i;
                entry.active=int(i)==app->bar_.selected;
                entry.loading=i<app->webTabs_.size()&&app->webTabs_[i].isLoading;
                if(tab.address.empty()){entry.title="Start Page";entry.origin="Start Page";}
                else if(tab.address=="safarium://history"){entry.title="History";entry.origin="History";}
                else if(tab.address.starts_with("http://")||tab.address.starts_with("https://")) {
                    // A URL query, credential or fragment may contain personal
                    // data. Supply the approved tab's website origin only.
                    entry.title=tab.title;
                    auto separator=tab.address.find("://");
                    auto authority=tab.address.substr(separator+3,tab.address.find_first_of("/?#",separator+3)-(separator+3));
                    auto user=authority.rfind('@');
                    if(user!=std::string::npos)authority.erase(0,user+1);
                    entry.origin=tab.address.substr(0,separator+3)+authority;
                }else{entry.title="Internal page";entry.origin="Internal page";}
                window.tabs.push_back(std::move(entry));
            }
            metadata.push_back(std::move(window));
        };
        if(visible(profile_->activeBrowserWindow))append(profile_->activeBrowserWindow);
        for(auto* app:profile_->browserWindows)if(app!=profile_->activeBrowserWindow)append(app);
        return metadata;
    };
    auto prompt=[host](const AIGate::Consent& consent,AIGate::Decide decide) {
        if(host->aiGateAlert_.isOpen()||host->privateLocked_||host->privateMode_||host->hasActiveFullscreenVideoSession()||
           host->isPermissionDialogOpen()||host->jsAlert_.isOpen()||host->extensionManagementAlert_.isOpen())return false;
        AlertOptions options;
        options.severity=AlertSeverity::Warning;
        options.headline="“"+consent.name+"” wants to view Safarium tabs";
        options.informativeText=consent.executable+" is requesting access to titles and website origins of your non-private tabs. "
            "Only the local client can use this permission. Page text, scripts, saved logins and extension data remain inaccessible. "
            "You can revoke access in Settings › AI.";
        options.actions={{1,"Allow",AlertActionRole::Default},{2,"Don't Allow",AlertActionRole::Cancel}};
        options.suppression=AlertSuppression{"Always allow “"+consent.name+"”",false};
        host->activateWindow();
        return host->aiGateAlert_.present(std::move(options),[decide=std::move(decide)](AlertResult result){
            decide(result.kind==AlertResultKind::Action&&result.actionID==1,result.suppressionChecked);
        });
    };
    gate.tick(list,prompt);
}
} // namespace safarium
