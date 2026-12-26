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
constexpr int generalCount = int(std::size(categories));
Rect categoryRow(Rect content, int i) {
    const float y = i < generalCount ? 20 + 31.f * i
                                     : 44 + 31.f * generalCount + 32.f * (i - generalCount);
    return {content.x, content.y + y, content.w, 30};
}

std::string siteDomain(const std::string& pattern) {
    if (pattern == "<all_urls>") return "*";
    auto start = pattern.find("://");
    if (start == std::string::npos || pattern.starts_with("file:")) return {};
    start += 3;
    return pattern.substr(start, pattern.find_first_of(":/", start) - start);
}

bool matchesSite(const std::string& domain, const std::string& host) {
    return domain == "*" || domain == host ||
           (domain.starts_with("*.") && (host == domain.substr(2) || host.ends_with(domain.substr(1))));
}

void configureExtensionPopup(PopUpButton& popup, bool allow, bool enabled) {
    if (popup.contextMenu.items.empty()) {
        configureSettingsPopup(popup);
        popup.addItem("Ask", 1);
        popup.addItem("Allow", 2);
    }
    popup.setValue(allow ? 2 : 1);
    popup.setEnabled(enabled);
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
    auto& sidebar = settingsUI_.websiteSidebar;
    if (sidebar.input(ev)) return true;
    auto& selectedID = settingsUI_.websiteExtensionID;
    if (ev.type == InputEvent::MouseDown && sidebar.frame.contains({ev.x,ev.y})) {
        int i = 0;
        for (; i < generalCount; ++i) {
            if (!categoryRow(sidebar.contentFrame(), i).contains({ev.x,ev.y})) continue;
            if (!selectedID.empty() || settingsWebsiteCatIdx_ != i) {
                selectedID.clear();
                settingsUI_.extDetails.reset();
                settingsWebsiteCatIdx_ = i;
                resetWebsitePolicyControls();
            }
            return true;
        }
        for (const auto& ext : extensionStore_.extensions()) {
            if (!ext.hasBroadWebAccess && ext.id != selectedID) continue;
            if (!categoryRow(sidebar.contentFrame(), i++).contains({ev.x,ev.y})) continue;
            if (selectedID != ext.id) {
                selectedID = ext.id;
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
    settingsUI_.websiteRemoveBtn.config.onClick = [this, policy] {
        if (settingsWebsiteSelection_.empty()) return;
        if (!settingsUI_.websiteExtensionID.empty()) {
            updateExtensionAccess(settingsWebsiteSelection_, false);
            settingsWebsiteSelection_.clear();
            return;
        }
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
    drawSettingsGlassPanel(ctx, out, card, 14.f);
    auto& sidebar = settingsUI_.websiteSidebar;
    auto& selectedID = settingsUI_.websiteExtensionID;
    std::vector<const InstalledExtension*> extensions;
    const InstalledExtension* selected = nullptr;
    int selectedIndex = -1;
    for (const auto& ext : extensionStore_.extensions()) {
        if (!ext.hasBroadWebAccess && ext.id != selectedID) continue;
        if (ext.id == selectedID) {
            selected = &ext;
            selectedIndex = generalCount + int(extensions.size());
        }
        extensions.push_back(&ext);
    }
    if (!selected && !selectedID.empty()) {
        selectedID.clear();
        settingsUI_.extDetails.reset();
        resetWebsitePolicyControls();
    }
    sidebar.frame = card.inset(6, 5);
    const int lastIndex = generalCount + int(extensions.size()) - 1;
    sidebar.contentSize = {sidebar.frame.w, categoryRow({}, lastIndex).bottom() + 2};
    if (settingsUI_.revealWebsiteExtension) {
        // The Settings window can still be shrinking from the taller Extensions pane.
        const float targetHeight = std::min(sidebar.frame.h, settingsPaneHeightFor(3) - 166);
        sidebar.scrollTo({0, selectedIndex < 0 ? 0.f : categoryRow({}, selectedIndex).bottom() + 2 - targetHeight});
        settingsUI_.revealWebsiteExtension = sidebar.frame.h > targetHeight && auxiliaryWindow_ == AuxiliaryWindow::Settings &&
                                             !prefersReducedMotion();
    }
    sidebar.content = [&](const ElementContext&, DrawList&, Rect content, ControlState) {
        text("General", content.x+8, content.y+10, 11.5f, FontWeight::Semibold, tc.textSecondary);
        for (int i = 0; i < generalCount + int(extensions.size()); ++i) {
            Rect row = categoryRow(content, i);
            if (i == generalCount)
                text("Extensions", row.x+8, row.y-14, 11.5f, FontWeight::Semibold, tc.textSecondary);
            const auto* ext = i < generalCount ? nullptr : extensions[i-generalCount];
            const bool active = selected ? selectedIndex == i : settingsWebsiteCatIdx_ == i;
            if (active) rect(row,8.5f,tc.accentBlue);
            else if (sidebar.frame.contains(ctx.mouse) && row.contains(ctx.mouse))
                rect(row,8.5f,ctx.darkMode?Vec4::hex(0xffffff,.08f):Vec4::hex(0,.05f));
            Rect badge{row.x+8,row.y+5,20,20};
            if (ext) {
                const auto image = images_.find("ext_ico:" + ext->id);
                if (image != images_.end() && image->second) {
                    ImageStyle style;
                    style.layer = ImageLayer::Overlay;
                    style.scale = ImageScale::Fit;
                    style.radius = 5;
                    out.drawImage(image->second, badge, style);
                } else text("sf:puzzlepiece.extension.fill",badge.center().x,badge.center().y,14,FontWeight::Regular,
                            active ? Vec4::hex(0xffffff) : tc.textSecondary,1);
            } else {
                rect(badge,5.5f,Vec4::hex(categories[i].badge));
                text(categories[i].symbol,badge.center().x,badge.center().y,10.5f,FontWeight::Semibold,Vec4::hex(0xffffff),1);
            }
            const auto weight = active ? FontWeight::Medium : FontWeight::Regular;
            std::string name = ext ? ext->name : categories[i].title;
            if (rendererRef_) name = rendererRef_->fitText(name, row.w-46, 12.5f, weight);
            text(name,badge.right()+8,row.center().y,12.5f,weight,active?Vec4::hex(0xffffff):tc.textPrimary);
        }
    };
    sidebar.draw(ctx,out);
    sidebar.content = {};

    const auto state = selected ? extensionDetailsFor(selectedID) : nullptr;
    const bool all = state && state->access == "ON_ALL_SITES";
    const bool editable = state && !state->access.empty() && !state->pending;
    float rightX=card.right()+16;
    float rightW=pane.right()-18-rightX;
    if (selected) {
        auto name = rendererRef_ ? rendererRef_->fitText(selected->name, rightW - 310, 13, FontWeight::Regular) : selected->name;
        text("Allow “" + name + "” to read and alter websites you visit", rightX+2,card.y+10,13,FontWeight::Regular,tc.textPrimary);
        text("and see your browsing history with the settings below.", rightX+2,card.y+27,13,FontWeight::Regular,tc.textPrimary);
    } else text(category.prompt,rightX+2,card.y+11,13,FontWeight::Regular,tc.textPrimary);
    settingsWebsiteRemove_ = {rightX, card.bottom() - (selected ? 66.f : 24.f), 76.f, 24.f};
    configureGlassCapsuleButton(settingsUI_.websiteRemoveBtn, "Remove");
    settingsUI_.websiteRemoveBtn.frame = settingsWebsiteRemove_;
    float listY = card.y + (selected ? 46 : 31);
    Rect list{rightX,listY,rightW,settingsWebsiteRemove_.y-12-listY};
    drawSettingsGlassPanel(ctx, out, list, 14.f);
    settingsWebsiteScroll_.frame=list.inset(6,4);
    settingsWebsiteScroll_.elastic=true;
    settingsWebsiteScroll_.showsIndicators=true;

    std::set<std::string> seen;
    std::vector<std::string> open,configured;
    auto gather = [&](const SafariumApp& app) {
        if (app.privateMode_) return;
        for (const auto& tab:app.bar_.tabs) if(tab.isWebPage()) {
            auto host = selected ? DescribedExtension::host(tab.address).value_or("")
                                 : BrowserSettingsStore::normalizeHost(tab.address);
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
    std::set<std::string> granted;
    if (state) {
        for (const auto& site : state->hosts) {
            const auto domain = siteDomain(site.pattern);
            if (!DescribedExtension::isValidHost(domain)) continue;
            if (!all && site.granted) granted.insert(domain);
            if (seen.insert(domain).second) configured.push_back(domain);
        }
    } else {
        for (const auto& [host,record] : settingsStore_.data().perSite)
            if ((record.configuredPolicies & websitePolicyBit(policy)) && !seen.contains(host)) configured.push_back(host);
    }
    if (!seen.contains(settingsWebsiteSelection_)) settingsWebsiteSelection_.clear();
    settingsUI_.websiteRemoveBtn.setEnabled(!settingsWebsiteSelection_.empty() &&
        (!state || (editable && granted.contains(settingsWebsiteSelection_))));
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
            const float width = state ? 88 : popupWidth(policy,rendererRef_);
            popup.frame={r.right()-8-width,r.y+6,width,24};
            if (state) {
                bool requested = false, allowed = false;
                for (const auto& site : state->hosts) {
                    if (!matchesSite(siteDomain(site.pattern),host)) continue;
                    requested = true;
                    allowed |= site.granted;
                }
                if (requested) {
                    configureExtensionPopup(popup, allowed, editable && (all || !allowed || granted.contains(host)));
                    popup.onCommit = [this,host,allowed](int value) {
                        if (allowed != (value == 2)) updateExtensionAccess(host, value == 2);
                    };
                } else {
                    popup.frame = {};
                    text(state->pending ? "Loading…" : state->access.empty() ? "Unavailable" : "Not requested",r.right()-14,r.center().y,12,FontWeight::Regular,
                         selected ? Vec4::hex(0xffffff) : tc.textSecondary,2);
                }
            } else {
                configurePopup(popup,policy);
                auto site = settingsStore_.siteSettingsForHost(host);
                bool explicitPolicy = (site.configuredPolicies | settingsStore_.data().defaultSite.configuredPolicies) & websitePolicyBit(policy);
                popup.setValue(policy == WebsitePolicy::Downloads && !explicitPolicy ? 1 : site.policyIndex(policy)+1);
                popup.onCommit=[this,host,policy](int index){
                    settingsStore_.setWebsitePolicy(host,policy,index-1);
                    applyWebsitePolicyChange(policy);
                };
            }
            Rect label{r.x+35,r.y,popup.frame.w > 0 ? popup.frame.x-r.x-45 : r.w-156,r.h};
            text(host,label.x,label.center().y,13,FontWeight::Regular,selected?Vec4::hex(0xffffff):tc.textPrimary,0,{label.x,label.y,label.w,label.h});
            if(popup.frame.w > 0 && !popup.isOpen()) popup.draw(ctx,out,rendererRef_);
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
    const float width = state ? 88 : popupWidth(policy,rendererRef_);
    settingsWebsiteDefault_.frame={list.right()-width,settingsWebsiteRemove_.y,width,24};
    if (state) {
        configureExtensionPopup(settingsWebsiteDefault_, all, editable);
        if (state->access.empty()) {
            settingsWebsiteDefault_.setValue(0);
            settingsWebsiteDefault_.placeholder = "—";
        }
        settingsWebsiteDefault_.onCommit = [this](int index) { updateExtensionAccess({}, index == 2); };
        const float y = settingsWebsiteRemove_.bottom() + 15;
        if (state->access.empty()) {
            text(state->pending ? "Loading website access…" : "This extension has no adjustable website permissions.",
                 rightX+2,y,12,FontWeight::Regular,tc.textSecondary);
        } else if (all) {
            text("sf:exclamationmark.triangle.fill",rightX+14,y+7,21,FontWeight::Medium,Vec4::hex(0xe7a122),1);
            text("This extension can read and alter pages on all websites it requests.",rightX+34,y,12,FontWeight::Regular,tc.textPrimary);
            text("Choose Ask for other websites to allow individual sites.",rightX+34,y+15,12,FontWeight::Regular,tc.textSecondary);
        } else {
            text("Ask requires a click on the extension to give it temporary access.",rightX+2,y,12,FontWeight::Regular,tc.textSecondary);
        }
    } else {
        configurePopup(settingsWebsiteDefault_,policy);
        auto defaultSite=settingsStore_.data().defaultSiteSettings();
        settingsWebsiteDefault_.setValue(policy==WebsitePolicy::Downloads && !(defaultSite.configuredPolicies&websitePolicyBit(policy))
            ? 1 : defaultSite.policyIndex(policy)+1);
        settingsWebsiteDefault_.onCommit=[this,policy](int index) {
            settingsStore_.setDefaultWebsitePolicy(policy,index-1);
            applyWebsitePolicyChange(policy);
        };
    }
    text(state ? "For other websites:" : "When visiting other websites:",settingsWebsiteDefault_.frame.x-10,settingsWebsiteRemove_.center().y,13,FontWeight::Regular,tc.textPrimary,2);
    settingsWebsiteDefault_.draw(ctx,out,rendererRef_);
    for(auto& [host,popup]:settingsWebsitePopups_) {
        if(popup.frame.w<=0) popup.close();
        else if(popup.isOpen()) popup.draw(ctx,out,rendererRef_);
    }
}

} // namespace safarium
