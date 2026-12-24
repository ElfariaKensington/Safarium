#include "safarium_app.hpp"
#include <algorithm>
#include <set>

namespace safarium {
using namespace lg;
namespace {
struct Category {
    const char* title;
    const char* symbol;
    uint32_t badge;
    const char* prompt;
};
constexpr Category categories[] = {
    {"Content Blockers","sf:checkmark.shield.fill",0x38c75c,"Enable content blockers on the websites below:"},
    {"Auto-Play","sf:play.fill",0xfa9e1f,"Allow websites below to automatically play media:"},
    {"Page Zoom","sf:plus.magnifyingglass",0xf2a824,"Set page zoom for the websites below:"},
    {"Camera","sf:video.fill",0x707580,"Allow websites below to use your camera:"},
    {"Microphone","sf:mic.fill",0x858a94,"Allow websites below to use your microphone:"},
    {"Screen Sharing","sf:rectangle.on.rectangle",0x33b0f2,"Allow websites below to share your screen:"},
    {"Location","sf:location.fill",0x1a80fa,"Allow websites below to request your location:"},
    {"Downloads","sf:arrow.down.circle.fill",0x856bf5,"Allow websites below to download files:"},
    {"Pop-up Windows","sf:macwindow.on.rectangle",0xeb5761,"Configure pop-up windows for the websites below:"},
    {"Notifications","sf:bell.badge.fill",0xf05247,"Allow websites below to send notifications:"}
};
std::vector<std::string> options(WebsitePolicy policy) {
    switch (policy) {
        case WebsitePolicy::ContentBlockers: return {"On", "Off"};
        case WebsitePolicy::AutoPlay: return {"Allow All Auto-Play", "Stop Media with Sound", "Never Auto-Play"};
        case WebsitePolicy::PageZoom: return {"50%", "75%", "85%", "100%", "115%", "125%", "150%", "175%", "200%", "250%", "300%"};
        case WebsitePolicy::Popups: return {"Block and Notify", "Block", "Allow"};
        default: return {"Ask", "Deny", "Allow"};
    }
}
Rect categoryRow(Rect pane, int i) {
    return {pane.x+24, pane.y+134 + i*32.f, 194, 30};
}
float popupWidth(WebsitePolicy policy, Renderer* renderer) {
    if (!renderer) return policy == WebsitePolicy::AutoPlay ? 202 : policy == WebsitePolicy::Popups ? 158 : 96;
    float widest = 0;
    for (const auto& label : options(policy))
        widest = std::max(widest, renderer->measureTextWidth(label, 13, FontWeight::Regular));
    return std::ceil(std::max(72.f, widest + 50.f));
}
void configurePopup(PopUpButton& popup, WebsitePolicy policy) {
    if (!popup.contextMenu.items.empty()) return;
    configureSettingsPopup(popup);
    const auto choices = options(policy);
    for (int i=0; i<int(choices.size()); ++i) popup.addItem(choices[i], i+1);
}
}

void SafariumApp::resetWebsitePolicyControls() {
    settingsWebsiteSelection_.clear();
    settingsWebsitePopups_.clear();
    settingsWebsiteDefault_ = {};
    settingsWebsiteRows_.clear();
    settingsWebsiteScroll_.scrollTo({});
    settingsUI_.websiteRemoveBtn.blur();
}

void SafariumApp::applyWebsitePolicyChange(WebsitePolicy policy) {
    WebEngine::shared().applySettings(settingsStore_.data());
    if (policy != WebsitePolicy::PageZoom) return;
    auto update = [](SafariumApp& app) {
        for (size_t i=0; i<app.webTabs_.size() && i<app.bar_.tabs.size(); ++i) {
            if (app.webTabs_[i].tab && app.bar_.tabs[i].isWebPage())
                app.webTabs_[i].tab->setZoomFactor(app.settingsStore_.siteSettingsForHost(app.bar_.tabs[i].address).pageZoom);
        }
        app.restoreZoomForActiveTab();
    };
    if (profile_->nativeLifecycle) {
        for (auto* browser : profile_->browserWindows) update(*browser);
    } else if (auxiliaryWindow_ == AuxiliaryWindow::None) update(*this);
}

bool SafariumApp::websiteSettingsPaneInput(const InputEvent& ev, const ElementContext& ctx, Rect pane) {
    for (auto& [host, popup] : settingsWebsitePopups_) {
        if (popup.isOpen()) { popup.input(ev, ctx); return true; }
    }
    if (settingsWebsiteDefault_.isOpen()) { settingsWebsiteDefault_.input(ev,ctx); return true; }
    if (ev.type == InputEvent::MouseDown) {
        for (int i=0; i<int(std::size(categories)); ++i) {
            if (!categoryRow(pane,i).contains({ev.x,ev.y})) continue;
            if (settingsWebsiteCatIdx_ != i) {
                settingsWebsiteCatIdx_ = i;
                resetWebsitePolicyControls();
            }
            return true;
        }
    }
    if (settingsWebsiteDefault_.input(ev,ctx)) return true;
    for (auto& [host, popup] : settingsWebsitePopups_) {
        if (popup.frame.w > 0 && popup.input(ev,ctx)) return true;
    }
    auto policy = static_cast<WebsitePolicy>(settingsWebsiteCatIdx_);
    settingsUI_.websiteRemoveBtn.setEnabled(!settingsWebsiteSelection_.empty());
    settingsUI_.websiteRemoveBtn.config.onClick = [this, policy] {
        if (settingsWebsiteSelection_.empty()) return;
        settingsStore_.removeWebsitePolicy(settingsWebsiteSelection_, policy);
        settingsWebsiteSelection_.clear();
        applyWebsitePolicyChange(policy);
    };
    if (settingsUI_.websiteRemoveBtn.input(ev)) return true;
    if (settingsWebsiteScroll_.input(ev)) return true;
    if (ev.type != InputEvent::MouseDown) return false;
    if (settingsWebsiteScroll_.frame.contains({ev.x,ev.y})) {
        for (auto& [host,row] : settingsWebsiteRows_) {
            if (row.contains({ev.x,ev.y})) {
                settingsWebsiteSelection_ = host;
                return true;
            }
        }
    }
    return false;
}

void SafariumApp::drawWebsiteSettingsPane(const ElementContext& ctx, DrawList& out, const ThemeColors& tc, Rect pane) {
    auto policy = static_cast<WebsitePolicy>(settingsWebsiteCatIdx_);
    const auto& category = categories[settingsWebsiteCatIdx_];
    auto rect = [&](Rect r,float radius,Vec4 color,Vec4 border={},float stroke=0.f) {
        out.uiOverlayRects.push_back(makeRectCmd(ctx,r,radius,color,border,stroke));
    };
    auto text = [&](const std::string& str,float x,float y,float size,FontWeight weight,Vec4 color,int align=0,Vec4 clip={}) {
        putTextCmd(ctx,out,str,x,y,size,weight,color,align,2,clip);
    };
    const Rect card{pane.x+18,pane.y+110,206,pane.h-156};
    drawSettingsGlassPanel(ctx, out, card, 14.f, true);
    text("General",card.x+14,card.y+15,11.5f,FontWeight::Semibold,tc.textSecondary);
    for (int i=0;i<int(std::size(categories));++i) {
        Rect row = categoryRow(pane,i);
        bool selected = settingsWebsiteCatIdx_ == i;
        if (selected) rect(row,8.5f,tc.accentBlue);
        else if (row.contains(ctx.mouse)) rect(row,8.5f,ctx.darkMode?Vec4::hex(0xffffff,.08f):Vec4::hex(0,.05f));
        Rect badge{row.x+8,row.y+5,20,20};
        rect(badge,5.5f,Vec4::hex(categories[i].badge));
        text(categories[i].symbol,badge.center().x,badge.center().y,10.5f,FontWeight::Semibold,Vec4::hex(0xffffff),1);
        text(categories[i].title,badge.right()+8,row.center().y,12.5f,selected?FontWeight::Medium:FontWeight::Regular,selected?Vec4::hex(0xffffff):tc.textPrimary);
    }

    float rightX=card.right()+16;
    float rightW=pane.right()-18-rightX;
    text(category.prompt,rightX+2,card.y+11,13,FontWeight::Regular,tc.textPrimary);
    settingsWebsiteRemove_ = {rightX, card.bottom() - 24.f, 76.f, 24.f};
    configureGlassCapsuleButton(settingsUI_.websiteRemoveBtn, "Remove");
    settingsUI_.websiteRemoveBtn.frame = settingsWebsiteRemove_;
    settingsUI_.websiteRemoveBtn.setEnabled(!settingsWebsiteSelection_.empty());
    Rect list{rightX,card.y+31,rightW,settingsWebsiteRemove_.y-12-(card.y+31)};
    drawSettingsGlassPanel(ctx, out, list, 14.f, true);
    settingsWebsiteScroll_.frame=list.inset(6,4);
    settingsWebsiteScroll_.elastic=true;
    settingsWebsiteScroll_.showsIndicators=true;

    std::set<std::string> seen;
    std::vector<std::string> open,configured;
    auto gather = [&](const SafariumApp& app) {
        if (app.privateMode_) return;
        for (const auto& tab:app.bar_.tabs) if(tab.isWebPage()) {
            auto host=BrowserSettingsStore::normalizeHost(tab.address);
            if (!host.empty() && seen.insert(host).second) open.push_back(std::move(host));
        }
    };
    if (profile_->nativeLifecycle) {
        for(auto* browser:profile_->browserWindows) gather(*browser);
    } else {
        if (!privateMode_ && auxiliaryWindow_==AuxiliaryWindow::None) gather(*this);
        if (auxiliaryWindow_==AuxiliaryWindow::Settings)
            for(const auto& host:profile_->settingsOpenHosts) if(seen.insert(host).second) open.push_back(host);
    }
    for(const auto& [host,record]:settingsStore_.data().perSite)
        if ((record.configuredPolicies&websitePolicyBit(policy)) && !seen.contains(host)) configured.push_back(host);
    std::sort(configured.begin(),configured.end());
    settingsWebsiteScroll_.contentSize={settingsWebsiteScroll_.frame.w,24.f+std::max<size_t>(1,open.size())*38.f+
        (configured.empty()?0.f:28.f+configured.size()*38.f)+6};
    settingsWebsiteRows_.clear();
    for(auto& [host,popup]:settingsWebsitePopups_) popup.frame={};

    settingsWebsiteScroll_.content = [&](const ElementContext&,DrawList&,Rect content,ControlState) {
        float y=content.y;
        auto header=[&](const char* title,float height) {
            text(title,content.x+9,y+height*.5f,11.5f,FontWeight::Semibold,tc.textSecondary);
            y+=height;
        };
        auto row=[&](const std::string& host) {
            Rect r{content.x,y,content.w-2,36};
            y+=38;
            if (r.bottom()<settingsWebsiteScroll_.frame.y || r.y>settingsWebsiteScroll_.frame.bottom()) return;
            settingsWebsiteRows_.push_back({host,r});
            bool selected=settingsWebsiteSelection_==host;
            if(selected) rect(r,8,tc.accentBlue);
            Rect iconRect{r.x+10,r.y+10,16,16};
            Image icon;
            auto findIcon = [&](const SafariumApp& app) {
                if (auto it=app.images_.find("ico:"+host); it!=app.images_.end() && it->second) icon=it->second;
            };
            findIcon(*this);
            if (!icon) for (auto* browser : profile_->browserWindows) {
                if (!browser->privateMode_) findIcon(*browser);
                if (icon) break;
            }
            if (icon) {
                ImageStyle style;
                style.layer=ImageLayer::Overlay;
                style.scale=ImageScale::Fit;
                out.drawImage(icon,iconRect,style);
            } else {
                text("sf:globe",iconRect.center().x,iconRect.center().y,14,FontWeight::Regular,
                     selected?Vec4::hex(0xffffff):tc.textSecondary,1);
            }
            auto& popup=settingsWebsitePopups_[host];
            configurePopup(popup,policy);
            popup.frame={r.right()-8-popupWidth(policy,rendererRef_),r.y+6,popupWidth(policy,rendererRef_),24};
            auto site = settingsStore_.siteSettingsForHost(host);
            bool explicitPolicy = (site.configuredPolicies | settingsStore_.data().defaultSite.configuredPolicies) & websitePolicyBit(policy);
            popup.setValue(policy == WebsitePolicy::Downloads && !explicitPolicy ? 1 : site.policyIndex(policy)+1);
            popup.onCommit=[this,host,policy](int index){
                settingsStore_.setWebsitePolicy(host,policy,index-1);
                applyWebsitePolicyChange(policy);
            };
            Rect label{r.x+35,r.y,popup.frame.x-r.x-45,r.h};
            text(host,label.x,label.center().y,13,FontWeight::Regular,selected?Vec4::hex(0xffffff):tc.textPrimary,0,{label.x,label.y,label.w,label.h});
            if(!popup.isOpen()) popup.draw(ctx,out,rendererRef_);
        };
        header("Currently Open Websites",24);
        if(open.empty()) {
            text("No websites are currently open.",content.x+10,y+17,13,FontWeight::Regular,tc.textSecondary);
            y+=38;
        } else for(const auto& host:open) row(host);
        if(!configured.empty()) {
            header("Configured Websites",28);
            for(const auto& host:configured) row(host);
        }
    };
    settingsWebsiteScroll_.draw(ctx,out);
    settingsWebsiteScroll_.content={};

    settingsUI_.websiteRemoveBtn.draw(ctx, out);
    configurePopup(settingsWebsiteDefault_,policy);
    settingsWebsiteDefault_.frame={list.right()-popupWidth(policy,rendererRef_),settingsWebsiteRemove_.y,popupWidth(policy,rendererRef_),24};
    auto defaultSite=settingsStore_.data().defaultSiteSettings();
    settingsWebsiteDefault_.setValue(policy==WebsitePolicy::Downloads && !(defaultSite.configuredPolicies&websitePolicyBit(policy))
        ? 1 : defaultSite.policyIndex(policy)+1);
    settingsWebsiteDefault_.onCommit=[this,policy](int index) {
        settingsStore_.setDefaultWebsitePolicy(policy,index-1);
        applyWebsitePolicyChange(policy);
    };
    text("When visiting other websites:",settingsWebsiteDefault_.frame.x-10,settingsWebsiteRemove_.center().y,13,FontWeight::Regular,tc.textPrimary,2);
    settingsWebsiteDefault_.draw(ctx,out,rendererRef_);
    for(auto& [host,popup]:settingsWebsitePopups_) {
        if(popup.frame.w<=0) popup.close();
        else if(popup.isOpen()) popup.draw(ctx,out,rendererRef_);
    }
}

} // namespace safarium
