#include "safarium_app.hpp"
#include <cmath>
#include <cstdlib>
#include <limits>

namespace safarium {
using namespace lg;
namespace {
double privateAutoLockDelay() {
    if (const char* raw = std::getenv("SAFARIUM_PRIVATE_LOCK_DELAY")) {
        char* end = nullptr;
        const auto delay = std::strtod(raw,&end);
        if (end != raw && !*end && std::isfinite(delay) && delay >= 1) return delay;
    }
    return 300;
}
constexpr float pi = 3.14159265358979323846f;
float lockEase(float t) {
    // Source ease (0.22, 0.61, 0.36, 1.0).
    float low=0, high=1;
    for(int i=0;i<14;++i) {
        float u=(low+high)/2, inv=1-u;
        float x=3*inv*inv*u*.22f+3*inv*u*u*.36f+u*u*u;
        if (x<t) low=u; else high=u;
    }
    float u=(low+high)/2, inv=1-u;
    return 3*inv*inv*u*.61f+3*inv*u*u+u*u*u;
}
float unlockEase(float t) {
    float low=0, high=1;
    for(int i=0;i<14;++i) {
        float u=(low+high)/2, inv=1-u;
        float x=3*inv*inv*u*.4f+3*inv*u*u*.2f+u*u*u;
        if (x<t) low=u; else high=u;
    }
    float u=(low+high)/2;
    return u*u*(3-2*u);
}
void drawFingerprint(const ElementContext& c, DrawList& out, Rect frame, Vec4 color) {
    // SafariBiometricScannerView.makeFingerprintRidgePaths, 42×42 flipped canvas.
    constexpr float cx=21, cy=20.58f;
    float scale=frame.w/42.f;
    auto dot=[&](Vec2 p) {
        if (std::hypot(p.x-21,p.y-21)>19.5f) return;
        float radius=.69f*scale;
        out.uiOverlayRects.push_back(makeRectCmd(c,{frame.x+p.x*scale-radius,frame.y+p.y*scale-radius,
            radius*2,radius*2},radius,color));
    };
    auto arc=[&](float r,float start,float end) {
        if(end<start) end+=360;
        int n=std::max(1,int(std::ceil((end-start)*pi*r/180/.48f)));
        for(int i=0;i<=n;++i) {
            float a=(start+(end-start)*float(i)/n)*pi/180;
            dot({cx+r*std::cos(a),cy+r*std::sin(a)});
        }
    };
    auto quad=[&](Vec2 a,Vec2 k,Vec2 b) {
        float length=std::hypot(k.x-a.x,k.y-a.y)+std::hypot(b.x-k.x,b.y-k.y);
        int n=std::max(1,int(std::ceil(length/.48f)));
        for(int i=0;i<=n;++i) {
            float t=float(i)/n, u=1-t;
            dot({u*u*a.x+2*u*t*k.x+t*t*b.x,u*u*a.y+2*u*t*k.y+t*t*b.y});
        }
    };
    arc(18,206,334);arc(18,150,192);arc(18,348,32);
    arc(15,196,356);arc(15,132,182);arc(15,10,52);
    quad({cx-13.6f,cy+12.5f},{cx-12.2f,cy+6.5f},{cx-12,cy});arc(12,180,322);
    arc(12,338,360);quad({cx+12,cy},{cx+12,cy+7.5f},{cx+9.8f,cy+14.2f});
    quad({cx-10.5f,cy+15.5f},{cx-9.1f,cy+8},{cx-9,cy});arc(9,180,360);
    quad({cx+9,cy},{cx+9,cy+3.6f},{cx+8,cy+7});
    quad({cx+7.4f,cy+10.2f},{cx+6.8f,cy+14},{cx+5.8f,cy+17.5f});
    quad({cx-7.4f,cy+17.8f},{cx-6.1f,cy+9.2f},{cx-6,cy});arc(6,180,360);
    quad({cx+6,cy},{cx+5.8f,cy+10},{cx+3.6f,cy+18.6f});
    quad({cx-3.6f,cy+9.4f},{cx-3,cy+4.8f},{cx-3,cy});arc(3,180,360);
    quad({cx+3,cy},{cx+2.9f,cy+10.2f},{cx+1.2f,cy+19.2f});
    quad({cx,cy+.5f},{cx-.2f,cy+10.2f},{cx-1.8f,cy+19.2f});
}
}

bool SafariumApp::privateLockEnabled() const {
    return privateMode_ && auxiliaryWindow_==AuxiliaryWindow::None && settingsStore_.data().requireTouchIDForPrivate;
}

void SafariumApp::cancelPrivateAuthentication() {
    ++privateAuthGeneration_;
    cancelDeviceAuth();
    cancelPasswordVerification();
    setEmbeddedAuthView(std::nullopt);
    privatePassword_.clearSecret();
    privatePassword_.setEnabled(true);
    privatePassword_.blur();
}

void SafariumApp::switchPrivatePasswordMode(bool password) {
    cancelPrivateAuthentication();
    privatePasswordMode_=password;
    privatePassword_.setEnabled(true);
    if (password && privateAuthCaps_.inlinePasswordVerification) {
        privatePassword_.frame=privateLockAction_;
        privatePassword_.focus();
    }
}

void SafariumApp::lockPrivateWindow(bool animated) {
    privateResignTime_.reset();
    if (!privateLockEnabled() || privateLocked_ || bar_.tabs.empty()) return;
    privateLocked_=true;
    privateAuthCaps_=queryDeviceAuthCapabilities();
    const float centerX=vpW_/2, centerY=(vpH_+Metrics::kToolbarHeight)/2-5;
    privateLockBadge_={centerX+13,centerY-71,36,36};
    privateLockAction_={centerX-110,centerY+57,220,28};
    privatePassword_.placeholder="Password";
    privatePassword_.config.height=26;
    privatePassword_.config.useGlassSurface=true;
    privatePassword_.config.fontSize=13;
    privatePassword_.config.fontWeight=FontWeight::Regular;
    privatePassword_.config.showClearButton=false;
    privatePassword_.overlay=true;
    privatePassword_.clearsOnDismiss=true;
    privatePassword_.onSubmit=[this](std::string secret){ submitPrivatePassword(std::move(secret)); };
    privatePassword_.onCancel=[this] {
        if(privateAuthCaps_.biometricsOrCompanion) { switchPrivatePasswordMode(false); authenticatePrivateWindow(); }
    };
    switchPrivatePasswordMode(!privateAuthCaps_.biometricsOrCompanion);
    privateLockBadgePressed_=privateLockPasswordPressed_=false;
    privateLockTrafficPress_=-1;
    privatePasswordShake_=0;
    privateLockExit_.snap(0);
    privateLockEntrance_.snap(animated && !prefersReducedMotion()?0.f:1.f);
    if (privateLockEntrance_.value<1) privateLockEntrance_.animateTo(1,.5f);

    bar_.dismissTabPreview();
    resetGestures();
    dismissPopovers();
    shareMenu_.close();
    webContextMenu_.close();
    sidebarMenu_.close();
    favoritesMenu_.close();
    startMenu_.close();
    historyMenu_.close();
    customizeSheet_.dismiss(true);
    bar_.customizing = false;
    if (fileDialogPending()) cancelFileDialog();
    addExtensionsMenu_.close();
    if (isFileDialogOpen() && !nativeFileDialogPending_) answerFileDialog({});
    for (auto& slot:webTabs_) if (slot.tab) slot.tab->setFocus(false);
    {
        std::lock_guard lock(pendingNewTabMu_);
        pendingNewTabUrls_.clear();
    }
    privateSavedAccessibility_=accessibilityNodes();
    setAccessibilityNodes({});
    windowCfg_.title="Private Browsing";
    setWindowTitle(windowCfg_.title);
    if(profile_->nativeLifecycle) refreshApplicationMenuBar();
}

void SafariumApp::unlockPrivateWindow(bool animated) {
    cancelPrivateAuthentication();
    if (!privateLocked_) return;
    privateLocked_=false;
    privateResignTime_.reset();
    privateLockExit_.snap(animated && !prefersReducedMotion()?1.f:0.f);
    if(privateLockExit_.value>0) privateLockExit_.animateTo(0,.28f);
    windowCfg_.title=settingsStore_.data().effectiveAppName() + " — Private Browsing";
    setWindowTitle(windowCfg_.title);
    setAccessibilityNodes(std::move(privateSavedAccessibility_));
    if(profile_->nativeLifecycle) refreshApplicationMenuBar();
    if (privateLockFocused_ && bar_.selected>=0 && bar_.selected<int(webTabs_.size()) && webTabs_[bar_.selected].tab)
        webTabs_[bar_.selected].tab->setFocus(true);
}

void SafariumApp::authenticatePrivateWindow() {
    if(!privateLocked_ || deviceAuthPending() || passwordVerificationPending()) return;
    if(privatePasswordMode_ && privateAuthCaps_.inlinePasswordVerification) {
        privatePassword_.focus();
        return;
    }
    if(!privateAuthCaps_.biometricsOrCompanion && privateAuthCaps_.inlinePasswordVerification) {
        switchPrivatePasswordMode(true);
        return;
    }
    if(!privateAuthCaps_.biometricsOrCompanion && !privateAuthCaps_.deviceOwnerAuth) {
        announceAccessibility("Authentication unavailable");
        return;
    }
    const bool ownerFallback=privatePasswordMode_ || !privateAuthCaps_.biometricsOrCompanion;
    if(!ownerFallback && privateAuthCaps_.embeddedViewSupported && privateLockBadge_.w>0)
        setEmbeddedAuthView(privateLockBadge_.inset(3));
    uint64_t generation=++privateAuthGeneration_;
    DeviceAuthRequest request{"unlock Private Browsing",ownerFallback,"Use Password...","Cancel"};
    bool started=requestDeviceAuth(std::move(request),[this,generation,ownerFallback](DeviceAuthResult result) {
        if(generation!=privateAuthGeneration_ || !privateLocked_) return;
        setEmbeddedAuthView(std::nullopt);
        if(result.status==DeviceAuthStatus::Matched) {
            unlockPrivateWindow(true);
        } else if(result.status==DeviceAuthStatus::FallbackRequested || result.status==DeviceAuthStatus::Unavailable) {
            if(privateAuthCaps_.inlinePasswordVerification) switchPrivatePasswordMode(true);
            else if(!ownerFallback) privatePasswordMode_=true;
            else announceAccessibility("Authentication unavailable");
        } else if(result.status==DeviceAuthStatus::Failed) {
            privatePasswordShake_=.36f;
            announceAccessibility("Authentication failed");
        }
    });
    if(!started) {
        setEmbeddedAuthView(std::nullopt);
        if(privateAuthCaps_.inlinePasswordVerification) switchPrivatePasswordMode(true);
    }
}

void SafariumApp::submitPrivatePassword(std::string password) {
    if(!privateLocked_ || !privatePasswordMode_ || passwordVerificationPending()) {
        lg::detail::secureZeroString(password);
        return;
    }
    if(password.empty()) { privatePasswordShake_=.36f; return; }
    if(!privateAuthCaps_.inlinePasswordVerification) {
        lg::detail::secureZeroString(password);
        return;
    }
    const uint64_t generation=++privateAuthGeneration_;
    privatePassword_.setEnabled(false);
    bool started=verifyCurrentUserPassword(std::move(password),[this,generation](DeviceAuthResult result) {
        if(generation!=privateAuthGeneration_ || !privateLocked_) return;
        if(result.status==DeviceAuthStatus::Matched) {
            unlockPrivateWindow(true);
            return;
        }
        privatePassword_.setEnabled(true);
        privatePassword_.focus();
        privatePassword_.editor.selectAll(time_);
        if(result.status!=DeviceAuthStatus::Cancelled) {
            privatePasswordShake_=.36f;
            announceAccessibility("Authentication failed");
        }
    });
    if(!started) {
        privatePassword_.setEnabled(true);
        privatePassword_.focus();
        privatePasswordShake_=.36f;
    }
}

void SafariumApp::tickPrivateLock(float dt) {
    if(!privateMode_ || auxiliaryWindow_!=AuxiliaryWindow::None) return;
    if(!privateLockEnabled()) {
        privateResignTime_.reset();
        if(privateLocked_) unlockPrivateWindow(true);
    } else if(!privateLocked_ && !privateLockFocused_ && privateResignTime_) {
        if(webFullscreen_) privateResignTime_.reset();
        else if(notificationTime()-*privateResignTime_>=privateAutoLockDelay()) lockPrivateWindow(true);
    }
    if(prefersReducedMotion()) {
        if(privateLockEntrance_.initialized) privateLockEntrance_.snap(1);
        if(privateLockExit_.initialized) privateLockExit_.snap(0);
        privatePasswordShake_=0;
    } else {
        privateLockEntrance_.step(dt,lockEase);
        privateLockExit_.step(dt,unlockEase);
        privatePasswordShake_=std::max(0.f,privatePasswordShake_-dt);
    }
}

void SafariumApp::onSystemSessionEvent(SystemSessionEvent event) {
    switch(event) {
        case SystemSessionEvent::ScreenLocked:
        case SystemSessionEvent::ScreenSaverStarted:
        case SystemSessionEvent::SessionResigned:
            profile_->aiGateSessionLocked=true;
            break;
        case SystemSessionEvent::WillSleep:
        case SystemSessionEvent::DisplaysDidSleep:
            profile_->aiGateSleeping=true;
            break;
        case SystemSessionEvent::ScreenUnlocked:
        case SystemSessionEvent::ScreenSaverStopped:
        case SystemSessionEvent::SessionActivated:
            profile_->aiGateSessionLocked=false;
            break;
        case SystemSessionEvent::DidWake:
        case SystemSessionEvent::DisplaysDidWake:
            profile_->aiGateSleeping=false;
            break;
    }
    if(profile_->aiGateSessionLocked||profile_->aiGateSleeping) {
        profile_->aiGate->disconnectAll();
        aiGateAlert_.dismiss();
    }
    if(!privateMode_ || auxiliaryWindow_!=AuxiliaryWindow::None) return;
    switch(event) {
        case SystemSessionEvent::ScreenLocked:
        case SystemSessionEvent::ScreenSaverStarted:
        case SystemSessionEvent::SessionResigned:
        case SystemSessionEvent::WillSleep:
        case SystemSessionEvent::DisplaysDidSleep:
            if(privateLocked_) cancelPrivateAuthentication();
            lockPrivateWindow(false);
            if (privateLocked_) {
                // The Swift source commits the replacement surface before sleep/session lock.
                requestImmediateFrame({.waitForCompletion=true,.allowWhileHidden=false});
            }
            break;
        case SystemSessionEvent::ScreenUnlocked:
        case SystemSessionEvent::ScreenSaverStopped:
        case SystemSessionEvent::SessionActivated:
        case SystemSessionEvent::DidWake:
        case SystemSessionEvent::DisplaysDidWake:
            if(privateLocked_ && privateLockFocused_) authenticatePrivateWindow();
            break;
    }
}

bool SafariumApp::privateLockInput(const InputEvent& ev) {
    using E=InputEvent;
    if (!privateMode_ || auxiliaryWindow_!=AuxiliaryWindow::None) return false;
    if(ev.type==E::FocusLost) {
        privateLockFocused_=false;
        if(privateLockEnabled() && !privateLocked_ && !webFullscreen_) privateResignTime_=notificationTime();
        if(privateLocked_) {
            bar_.input(ev);
            privatePassword_.input(ev,time_);
            privateLockPasswordPressed_=privateLockBadgePressed_=false;
            privateLockTrafficPress_=-1;
            return true;
        }
    } else if(ev.type==E::FocusGained) {
        privateLockFocused_=true;
        if(privateLockEnabled() && !webFullscreen_ && privateResignTime_ &&
           notificationTime()-*privateResignTime_>=privateAutoLockDelay()) lockPrivateWindow(true);
        privateResignTime_.reset();
        if(privateLocked_) {
            bar_.input(ev);
            authenticatePrivateWindow();
            return true;
        }
    }
    if(!privateLocked_) return false;
    if(ev.type==E::PointerLeave) mouse_={-100,-100};
    if(ev.type==E::MouseMove || ev.type==E::MouseDown || ev.type==E::MouseUp) mouse_={ev.x,ev.y};
    if(ev.type==E::MouseDown) {
        pointerDown_=true;
        privateLockTrafficPress_=hitTestTrafficLights(mouse_,windowCfg_.trafficLights);
        privateLockBadgePressed_=!privatePasswordMode_ && privateLockBadge_.contains(mouse_);
        privateLockPasswordPressed_=(!privatePasswordMode_ || !privateAuthCaps_.inlinePasswordVerification) && privateLockAction_.contains(mouse_);
    }
    if(ev.type==E::MouseUp) {
        pointerDown_=false;
        int light=hitTestTrafficLights(mouse_,windowCfg_.trafficLights);
        if(privateLockTrafficPress_>=0 && light==privateLockTrafficPress_ && bar_.windowAction) {
            privateLockTrafficPress_=-1;
            bar_.windowAction(light);
            return true;
        }
        privateLockTrafficPress_=-1;
        bool password=std::exchange(privateLockPasswordPressed_,false) && privateLockAction_.contains(mouse_);
        bool badge=std::exchange(privateLockBadgePressed_,false) && privateLockBadge_.contains(mouse_);
        if(password) {
            switchPrivatePasswordMode(true);
            if(!privateAuthCaps_.inlinePasswordVerification) authenticatePrivateWindow();
            return true;
        }
        if(badge) { authenticatePrivateWindow(); return true; }
    }
    if(ev.type==E::KeyDown && (ev.cmd || ev.ctrl)) {
        char key=ev.ch>=1 && ev.ch<=26?char('a'+ev.ch-1):char(std::tolower(static_cast<unsigned char>(ev.ch)));
        if(key=='n') {
            auto child=std::make_shared<SafariumApp>(ev.shift,profile_);
            child->openInitialTabs(false);
            openWindow(child,WindowKind::Independent);
            return true;
        }
        if(key==',') { setSettingsTab(0); setSettingsSheetOpen(true); return true; }
        if(key=='q') { requestApplicationQuit(); return true; }
        if(key=='m' && bar_.windowAction) { bar_.windowAction(1); return true; }
        if(key=='w' && ev.shift) { closeWindow(); return true; }
        if(!privatePasswordMode_ || (key!='a' && key!='c' && key!='v' && key!='x' && key!='z')) return true;
    }
    if(privatePasswordMode_ && privateAuthCaps_.inlinePasswordVerification) {
        privatePassword_.input(ev,time_);
    } else if(ev.type==E::KeyDown && !ev.cmd && !ev.ctrl &&
              (ev.keyCode==KeyCode::Return || ev.keyCode==KeyCode::KeypadEnter || ev.ch==' ')) {
        authenticatePrivateWindow();
    }
    return true;
}

void SafariumApp::disablePrivateLockAfterAuthentication() {
    auto& flag=settingsStore_.data().requireTouchIDForPrivate;
    if (!flag) return;
    flag=false;
    if(!settingsStore_.save()) { flag=true; return; }
    for(auto* window:profile_->browserWindows) if(window->privateLocked_) window->unlockPrivateWindow(true);
}

void SafariumApp::togglePrivateLockPreference() {
    auto& flag=settingsStore_.data().requireTouchIDForPrivate;
    if(!flag) { flag=true; if(!settingsStore_.save()) flag=false; return; }
    if(deviceAuthPending() || passwordVerificationPending() || privatePreferenceAlert_.isOpen()) return;
    const auto caps=queryDeviceAuthCapabilities();
    uint64_t generation=++privateAuthGeneration_;
    auto result=[this,generation](DeviceAuthResult auth) {
        if(generation==privateAuthGeneration_ && auth.status==DeviceAuthStatus::Matched)
            disablePrivateLockAfterAuthentication();
    };
    if(caps.deviceOwnerAuth) {
        requestDeviceAuth({"turn off locked Private Browsing",true,"","Cancel"},std::move(result));
    } else if(caps.inlinePasswordVerification) {
        AlertOptions options;
        options.headline="Turn off locked Private Browsing?";
        options.informativeText="Enter your password to turn off locked Private Browsing.";
        options.prompt=AlertPrompt{"","Password",true,true};
        options.actions={{1,"OK",AlertActionRole::Default},{2,"Cancel",AlertActionRole::Cancel}};
        privatePreferenceAlert_.present(std::move(options),[this,result=std::move(result)](AlertResult answer) mutable {
            if(!answer.promptText) return;
            if(answer.kind==AlertResultKind::Action && answer.actionID==1 && !answer.promptText->empty())
                verifyCurrentUserPassword(std::move(*answer.promptText),std::move(result));
            else lg::detail::secureZeroString(*answer.promptText);
        });
    } else announceAccessibility("Authentication unavailable");
}

void SafariumApp::drawPrivateLock(const ElementContext& c, DrawList& out, Renderer& renderer) {
    const float alpha=privateLocked_?1.f:privateLockExit_.value;
    const float entrance=privateLockEntrance_.value;
    const bool dark=c.darkMode;
    Vec4 background=Vec4::hex(dark?0x1e1e1e:0xffffff,alpha);
    Vec4 ink=Vec4::hex(dark?0xffffff:0x252525,alpha*entrance);
    Vec4 glyph=dark?Vec4::hex(0xffffff,.18f*alpha*entrance):Vec4::hex(0xe6e6e6,alpha*entrance);
    out.beginOverlayGroup();
    auto rect=[&](Rect r,float radius,Vec4 fill,Vec4 border={},float stroke=0.f,Vec4 shadow={},float blur=0.f,float offsetY=0.f) {
        out.uiOverlayRects.push_back(makeRectCmd(c,r,radius,fill,border,stroke,shadow,blur,offsetY));
    };
    rect({0,0,vpW_,vpH_},0,background);
    rect({0,Metrics::kToolbarHeight,vpW_,.5f},0,dark?Vec4::hex(0xffffff,.08f*alpha):Vec4::hex(0xf4f4f4,alpha));
    const float x=vpW_/2, y=(vpH_+Metrics::kToolbarHeight)/2-5;
    const float scale=.96f+.04f*entrance;
    auto scaled=[&](Rect r){return Rect{x+(r.x-x)*scale,y+(r.y-y)*scale,r.w*scale,r.h*scale};};
    Rect lock=scaled({x-27,y-123,54,76});
    // The source's arched shackle is a 7-point stroke with a 54% wide arch.
    float shackleStroke=std::round(54*.135f)*scale;
    float archW=54*.54f*scale, bodyTop=std::round(76*.415f)*scale;
    float shackleTop=lock.y+shackleStroke*.5f;
    Rect outer{lock.center().x-archW/2-shackleStroke/2,lock.y,archW+shackleStroke,bodyTop+7*scale};
    rect(outer,(archW+shackleStroke)/2,glyph);
    Rect inner{outer.x+shackleStroke,shackleTop+shackleStroke*.5f,outer.w-2*shackleStroke,outer.h+1};
    rect(inner,std::max(1.f,inner.w/2),background);
    rect({lock.x,lock.y+bodyTop,lock.w,lock.h-bodyTop},std::round(54*.155f)*scale,glyph);
    privateLockBadge_=scaled({x+13,y-123+52,36,36});
    privateLockAction_=scaled({x-110,y+57,220,28});
    if(!privatePasswordMode_) {
        Vec4 badge=Vec4::hex(dark?0x2c2c2e:0xffffff,alpha*entrance);
        rect(privateLockBadge_,privateLockBadge_.w/2,badge,{},0,Vec4::hex(0,.16f*alpha),4.5f,-2);
        if(privateAuthCaps_.biometryLabel=="Touch ID" || privateAuthCaps_.biometryLabel.empty()) {
            Vec4 color=Vec4::hex(0xff335a,alpha*entrance);
            if(deviceAuthPending() && !prefersReducedMotion()) color.w*=.79f+.21f*std::cos(time_*3.3f);
            drawFingerprint(c,out,privateLockBadge_.inset(4),color);
        } else {
            putTextCmd(c,out,"sf:person.crop.circle",privateLockBadge_.center().x,privateLockBadge_.center().y,
                       24*scale,FontWeight::Regular,Vec4::hex(0xff335a,alpha*entrance),1,2);
        }
    }
    putTextCmd(c,out,"Private Browsing Is Locked",x,y,22*scale,FontWeight::Bold,ink,1,2);
    auto name=privateAuthCaps_.currentUserDisplayName;
    std::string user=name.empty()?"the current user":"the user “"+name+"”";
    std::string method=privateAuthCaps_.biometryLabel.empty()?"Touch ID":privateAuthCaps_.biometryLabel;
    std::string subtitle=privatePasswordMode_?"Enter the password for "+user+" to view locked tabs.":
        method+" or enter the password for "+user+" to view locked tabs.";
    putTextCmd(c,out,subtitle,x,y+30*scale,16*scale,FontWeight::Regular,ink,1,2,{32,0,vpW_-64,vpH_});

    if(privateLocked_) {
        if(privatePasswordMode_ && privateAuthCaps_.inlinePasswordVerification) {
            privatePassword_.frame=privateLockAction_;
            privatePassword_.frame.h=26;
            if(privateLockFocused_ && !passwordVerificationPending() && !privatePassword_.state().focused)
                privatePassword_.focus();
            if(privatePasswordShake_>0 && !prefersReducedMotion())
                privatePassword_.frame.x+=std::sin((.36f-privatePasswordShake_)*70)*10*privatePasswordShake_/.36f;
            privatePassword_.draw(c,out,renderer);
        } else {
            bool pressed=privateLockPasswordPressed_ && privateLockAction_.contains(mouse_);
            Vec4 fill=dark?Vec4::hex(0xffffff,(pressed?.22f:.14f)*alpha*entrance):
                Vec4::hex(pressed?0xdadada:0xececec,alpha*entrance);
            rect(privateLockAction_,privateLockAction_.h/2,fill);
            putTextCmd(c,out,"Use Password...",privateLockAction_.center().x,privateLockAction_.center().y,13*scale,
                       FontWeight::Medium,ink,1,2);
        }
        std::vector<AccessibilityNode> nodes;
        AccessibilityNode title;
        title.identifier="private-lock-title"; title.role="staticText"; title.label="Private Browsing Is Locked";
        title.frame={32,y-14,vpW_-64,28}; nodes.push_back(std::move(title));
        AccessibilityNode action;
        action.identifier="private-lock-password";
        action.role=privatePasswordMode_&&privateAuthCaps_.inlinePasswordVerification?"secureTextField":"button";
        action.label=privatePasswordMode_&&privateAuthCaps_.inlinePasswordVerification?"Password":"Use Password...";
        action.frame=privateLockAction_;
        action.secureEntry=privatePasswordMode_&&privateAuthCaps_.inlinePasswordVerification;
        action.focused=action.secureEntry&&privatePassword_.state().focused;
        action.onActivate=[this] { if(!privateLocked_) return; switchPrivatePasswordMode(true); if(!privateAuthCaps_.inlinePasswordVerification) authenticatePrivateWindow(); };
        nodes.push_back(std::move(action));
        if(!privatePasswordMode_) {
            AccessibilityNode badge;
            badge.identifier="private-lock-biometric"; badge.role="button"; badge.label="Unlock with "+method;
            badge.frame=privateLockBadge_; badge.onActivate=[this]{authenticatePrivateWindow();};
            nodes.push_back(std::move(badge));
        }
        const auto& previous=accessibilityNodes();
        auto sameFrame=[](Rect a,Rect b){return a.x==b.x&&a.y==b.y&&a.w==b.w&&a.h==b.h;};
        if(previous.size()!=nodes.size() || previous[1].role!=nodes[1].role ||
           previous[1].focused!=nodes[1].focused || !sameFrame(previous[1].frame,nodes[1].frame))
            setAccessibilityNodes(std::move(nodes));
    }
    drawTrafficLights(c,out,windowCfg_.trafficLights,c.mouse.x<100&&c.mouse.y<Metrics::kToolbarHeight,privateLockTrafficPress_,true);
}
} // namespace safarium
