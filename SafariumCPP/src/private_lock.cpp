#include "safarium_app.hpp"
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace safarium {
using namespace lg;
namespace {
// Clear rejected or abandoned input before releasing its storage.
void erasePassword(std::string& password) {
    volatile char* bytes = password.data();
    for (size_t i = 0; i < password.size(); ++i) bytes[i] = 0;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    password.clear();
}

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
// 4x supersampled anti-aliased vector padlock matching Swift SafariLockedPadlockGlyphView (54 x 76 pt).
const Image& lockedPadlockArtwork() {
    static const Image img = []() {
        constexpr int S = 4;
        constexpr float W = 54.f, H = 76.f;
        constexpr int pw = int(W) * S, ph = int(H) * S;
        const float shackleStroke = std::round(W * 0.135f); // 7.0
        const float archW = W * 0.54f;                      // 29.16
        const float archR = archW * 0.5f;                   // 14.58
        const float archCx = W * 0.5f;                      // 27.0
        const float archCy = shackleStroke * 0.5f + archR;  // 18.08
        const float bodyTop = std::round(H * 0.415f);       // 32.0
        const float bodyH = H - bodyTop;
        const float bodyR = std::round(W * 0.155f);         // 8.0
        const float halfStroke = shackleStroke * 0.5f;

        std::vector<uint8_t> px(size_t(pw * ph * 4), 0);
        for (int j = 0; j < ph; ++j) {
            const float y = (float(j) + 0.5f) / float(S);
            for (int i = 0; i < pw; ++i) {
                const float x = (float(i) + 0.5f) / float(S);
                // Body SDF (rounded rect [0..W] x [bodyTop..H], radius bodyR)
                const float bx = std::abs(x - W * 0.5f) - (W * 0.5f - bodyR);
                const float by = std::abs(y - (bodyTop + bodyH * 0.5f)) - (bodyH * 0.5f - bodyR);
                const float dBody = std::hypot(std::max(bx, 0.f), std::max(by, 0.f)) +
                                    std::min(std::max(bx, by), 0.f) - bodyR;

                // Shackle U-arch SDF (butt-capped vertical legs from archCy..bodyTop+4 + top semicircle)
                float dShackle = 1e6f;
                if (y <= archCy) {
                    const float dCenter = std::hypot(x - archCx, y - archCy);
                    dShackle = std::abs(dCenter - archR) - halfStroke;
                } else if (y <= bodyTop + 4.f) {
                    const float dxLeg = std::min(std::abs(x - (archCx - archR)), std::abs(x - (archCx + archR)));
                    const float dyCap = y - (bodyTop + 4.f);
                    dShackle = std::max(dxLeg - halfStroke, dyCap);
                }
                const float d = std::min(dBody, dShackle);
                const float cov = clampf(0.5f - d * float(S), 0.f, 1.f);
                if (cov <= 0.f) continue;
                const uint8_t a = static_cast<uint8_t>( std::lround(cov * 255.f) );
                uint8_t* p = px.data() + (j * pw + i) * 4;
                p[0] = a; p[1] = a; p[2] = a; p[3] = a;
            }
        }
        return Image::fromPixels(pw, ph, px, PixelFormat::PremultipliedRGBA8);
    }();
    return img;
}

// 4x supersampled anti-aliased vector Touch ID fingerprint matching Swift TouchIDVectorGlyphView (42x42 canvas -> 28pt).
const Image& touchIdFingerprintArtwork() {
    static const Image img = []() {
        constexpr int pw = 112, ph = 112; // 28pt @ 4x
        constexpr float scaleToCanvas = 42.f / float(pw);
        constexpr float cx = 21.f, cy = 20.58f;
        struct Seg { Vec2 a, b; };
        std::vector<Seg> segs;
        auto addArc = [&](float r, float startDeg, float endDeg) {
            if (endDeg < startDeg) endDeg += 360.f;
            int n = std::max(8, int(std::ceil((endDeg - startDeg) * 0.5f)));
            Vec2 prev{cx + r * std::cos(startDeg * pi / 180.f), cy + r * std::sin(startDeg * pi / 180.f)};
            for (int k = 1; k <= n; ++k) {
                float ang = (startDeg + (endDeg - startDeg) * float(k) / float(n)) * pi / 180.f;
                Vec2 cur{cx + r * std::cos(ang), cy + r * std::sin(ang)};
                segs.push_back({prev, cur});
                prev = cur;
            }
        };
        auto addQuad = [&](Vec2 a, Vec2 ctrl, Vec2 b) {
            constexpr int n = 18;
            Vec2 prev = a;
            for (int k = 1; k <= n; ++k) {
                float t = float(k) / float(n), u = 1.f - t;
                Vec2 cur{u * u * a.x + 2.f * u * t * ctrl.x + t * t * b.x,
                         u * u * a.y + 2.f * u * t * ctrl.y + t * t * b.y};
                segs.push_back({prev, cur});
                prev = cur;
            }
        };
        addArc(18, 206, 334); addArc(18, 150, 192); addArc(18, 348, 32);
        addArc(15, 196, 356); addArc(15, 132, 182); addArc(15, 10, 52);
        addQuad({cx - 13.6f, cy + 12.5f}, {cx - 12.2f, cy + 6.5f}, {cx - 12.f, cy}); addArc(12, 180, 322);
        addArc(12, 338, 360); addQuad({cx + 12.f, cy}, {cx + 12.f, cy + 7.5f}, {cx + 9.8f, cy + 14.2f});
        addQuad({cx - 10.5f, cy + 15.5f}, {cx - 9.1f, cy + 8.f}, {cx - 9.f, cy}); addArc(9, 180, 360);
        addQuad({cx + 9.f, cy}, {cx + 9.f, cy + 3.6f}, {cx + 8.f, cy + 7.f});
        addQuad({cx + 7.4f, cy + 10.2f}, {cx + 6.8f, cy + 14.f}, {cx + 5.8f, cy + 17.5f});
        addQuad({cx - 7.4f, cy + 17.8f}, {cx - 6.1f, cy + 9.2f}, {cx - 6.f, cy}); addArc(6, 180, 360);
        addQuad({cx + 6.f, cy}, {cx + 5.8f, cy + 10.f}, {cx + 3.6f, cy + 18.6f});
        addQuad({cx - 3.6f, cy + 9.4f}, {cx - 3.f, cy + 4.8f}, {cx - 3.f, cy}); addArc(3, 180, 360);
        addQuad({cx + 3.f, cy}, {cx + 2.9f, cy + 10.2f}, {cx + 1.2f, cy + 19.2f});
        addQuad({cx, cy + 0.5f}, {cx - 0.2f, cy + 10.2f}, {cx - 1.8f, cy + 19.2f});

        constexpr float halfStroke = 0.72f; // 1.44pt stroke in 42x42 canvas
        std::vector<uint8_t> px(size_t(pw * ph * 4), 0);
        for (int j = 0; j < ph; ++j) {
            const float y = (float(j) + 0.5f) * scaleToCanvas;
            for (int i = 0; i < pw; ++i) {
                const float x = (float(i) + 0.5f) * scaleToCanvas;
                const float clipD = std::hypot(x - 21.f, y - 21.f) - 19.5f;
                if (clipD > 0.6f) continue;
                float minD = 1e6f;
                for (const auto& s : segs) {
                    const float vx = s.b.x - s.a.x, vy = s.b.y - s.a.y;
                    const float lenSq = vx * vx + vy * vy;
                    const float t = lenSq > 1e-6f ? clampf(((x - s.a.x) * vx + (y - s.a.y) * vy) / lenSq, 0.f, 1.f) : 0.f;
                    const float d = std::hypot(x - (s.a.x + t * vx), y - (s.a.y + t * vy));
                    if (d < minD) minD = d;
                }
                const float d = std::max(minD - halfStroke, clipD);
                const float cov = clampf(0.5f - d / scaleToCanvas, 0.f, 1.f);
                if (cov <= 0.f) continue;
                const uint8_t a = static_cast<uint8_t>(std::lround(cov * 255.f));
                uint8_t* p = px.data() + (j * pw + i) * 4;
                p[0] = a; p[1] = a; p[2] = a; p[3] = a;
            }
        }
        return Image::fromPixels(pw, ph, px, PixelFormat::PremultipliedRGBA8);
    }();
    return img;
}
}

bool SafariumApp::privateLockEnabled() const {
    return privateMode_ && auxiliaryWindow_==AuxiliaryWindow::None && settingsStore_.data().requireTouchIDForPrivate;
}

bool SafariumApp::hasActiveFullscreenVideoSession() const {
    return webFullscreen_ || (fullscreenHost_ && fullscreenHost_->hasActiveSession());
}

void SafariumApp::syncWindowTitle() {
    if (auxiliaryWindow_ != AuxiliaryWindow::None) return;
    std::string nextTitle;
    if (privateLocked_) {
        nextTitle = "Private Browsing";
    } else {
        const std::string appName = settingsStore_.data().effectiveAppName();
        std::string cleanTitle;
        if (bar_.selected >= 0 && bar_.selected < int(bar_.tabs.size()) && !bar_.tabs[bar_.selected].address.empty()) {
            const auto& raw = bar_.tabs[bar_.selected].title;
            const auto first = raw.find_first_not_of(" \t\r\n");
            if (first != std::string::npos) {
                const auto last = raw.find_last_not_of(" \t\r\n");
                cleanTitle = raw.substr(first, last - first + 1);
            }
        }
        const std::string baseTitle = cleanTitle.empty()
            ? (privateMode_ ? (appName + " — Private") : appName)
            : cleanTitle;
        nextTitle = (privateMode_ && baseTitle.find("Private") == std::string::npos)
            ? (baseTitle + " — Private")
            : baseTitle;
    }
    if (windowCfg_.title != nextTitle) {
        windowCfg_.title = std::move(nextTitle);
        setWindowTitle(windowCfg_.title);
    }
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
    closePictureInPicture(true, true, false, false);
    privateAuthCaps_=queryDeviceAuthCapabilities();
    const float centerX=vpW_/2, centerY=(vpH_+Metrics::kToolbarHeight)/2-5;
    privateLockBadge_={centerX+13,centerY-71,36,36};
    privateLockAction_={centerX-110,centerY+57,220,28};
    privatePassword_.placeholder="Password";
    privatePassword_.config.height=26;
    privatePassword_.config.cornerRadius=6.f;
    privatePassword_.config.useGlassSurface=false;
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

    if (fullscreenHost_ && fullscreenHost_->hasActiveSession()) fullscreenHost_->cancelImmediately();
    if (webFullscreen_) setWebFullscreen(false);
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
    httpWarningAlert_.dismiss();
    formResubmitAlert_.dismiss();
    if (isPermissionDialogOpen()) permissionAlert_.dismiss();
    if (jsAlert_.isOpen()) answerJsDialog(false);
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
    syncWindowTitle();
    if(profile_->nativeLifecycle) refreshApplicationMenuBar();
}

void SafariumApp::unlockPrivateWindow(bool animated) {
    cancelPrivateAuthentication();
    if (!privateLocked_) return;
    privateLocked_=false;
    privateResignTime_.reset();
    privateLockExit_.snap(animated && !prefersReducedMotion()?1.f:0.f);
    if(privateLockExit_.value>0) privateLockExit_.animateTo(0,.28f);
    syncWindowTitle();
    setAccessibilityNodes(std::move(privateSavedAccessibility_));
    if(profile_->nativeLifecycle) refreshApplicationMenuBar();
    if (privateLockFocused_ && bar_.selected>=0 && bar_.selected<int(webTabs_.size()) && webTabs_[bar_.selected].tab)
        webTabs_[bar_.selected].tab->setFocus(true);
    else if (privateLockFocused_ && activeTabIsStartPage())
        bar_.focusAddress();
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
        erasePassword(password);
        return;
    }
    if(password.empty()) { privatePasswordShake_=.36f; return; }
    if(!privateAuthCaps_.inlinePasswordVerification) {
        erasePassword(password);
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
        if(hasActiveFullscreenVideoSession()) privateResignTime_.reset();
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
        if(privateLockEnabled() && !privateLocked_ && !hasActiveFullscreenVideoSession()) privateResignTime_=notificationTime();
        if(privateLocked_) {
            bar_.input(ev);
            privatePassword_.input(ev,time_);
            privateLockPasswordPressed_=privateLockBadgePressed_=false;
            privateLockTrafficPress_=-1;
            return true;
        }
    } else if(ev.type==E::FocusGained) {
        privateLockFocused_=true;
        if(privateLockEnabled() && !hasActiveFullscreenVideoSession() && privateResignTime_ &&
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
        privateLockTrafficPress_=bar_.lights.visible ? hitTestTrafficLights(mouse_,bar_.lights) : -1;
        privateLockBadgePressed_=!privatePasswordMode_ && privateLockBadge_.contains(mouse_);
        privateLockPasswordPressed_=(!privatePasswordMode_ || !privateAuthCaps_.inlinePasswordVerification) && privateLockAction_.contains(mouse_);
    }
    if(ev.type==E::MouseUp) {
        pointerDown_=false;
        int light=bar_.lights.visible ? hitTestTrafficLights(mouse_,bar_.lights) : -1;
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
    if(ev.type==E::KeyDown) {
        char key=ev.ch>=1 && ev.ch<=26?char('a'+ev.ch-1):char(std::tolower(static_cast<unsigned char>(ev.ch)));
#ifdef __APPLE__
        if(ev.cmd && ev.ctrl && !ev.alt && key=='f') {
            setWindowFullscreen(!isWindowFullscreen());
            return true;
        }
        const bool primary = ev.cmd && !ev.ctrl;
#else
        const bool primary = ev.ctrl && !ev.cmd;
#endif
        if(primary) {
            if(!ev.alt && key=='n') {
                auto child=std::make_shared<SafariumApp>(ev.shift,profile_);
                child->openInitialTabs(false);
                openWindow(child,WindowKind::Independent);
                return true;
            }
            if(!ev.alt && !ev.shift && key==',') { setSettingsTab(0); setSettingsSheetOpen(true); return true; }
            if(!ev.alt && !ev.shift && key=='q') { requestApplicationQuit(); return true; }
            if(!ev.alt && !ev.shift && key=='m' && bar_.windowAction) { bar_.windowAction(1); return true; }
            if(!ev.alt && ev.shift && key=='w') { closeWindow(); return true; }
            if(privatePasswordMode_ && privateAuthCaps_.inlinePasswordVerification && !ev.alt &&
               (key=='a' || key=='c' || key=='v' || key=='x' || key=='z')) {
                privatePassword_.input(ev,time_);
            }
            return true;
        }
        if(ev.cmd || ev.ctrl) return true;
    }
    if(privatePasswordMode_ && privateAuthCaps_.inlinePasswordVerification) {
        privatePassword_.input(ev,time_);
    } else if(ev.type==E::KeyDown && !ev.cmd && !ev.ctrl && !ev.alt &&
              (ev.keyCode==KeyCode::Return || ev.keyCode==KeyCode::KeypadEnter || ev.keyCode==49u || ev.ch==' ')) {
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
            else erasePassword(*answer.promptText);
        });
    } else announceAccessibility("Authentication unavailable");
}

void SafariumApp::drawPrivateLock(const ElementContext& c, DrawList& out, Renderer& renderer) {
    const float alpha = privateLocked_ ? 1.f : privateLockExit_.value;
    const float entrance = privateLockEntrance_.value;
    const bool dark = c.darkMode;
    const Vec4 background = Vec4::hex(dark ? 0x1e1e1e : 0xffffff, alpha);
    const Vec4 ink = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.96f * alpha * entrance)
                          : Vec4::rgba(0.f, 0.f, 0.f, 0.85f * alpha * entrance);
    const Vec4 glyphTint = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.18f * alpha * entrance)
                                : Vec4::rgba(230.f / 255.f, 230.f / 255.f, 230.f / 255.f, alpha * entrance);
    const DrawList::ScopedOverlayGroup lockGroup(out, DrawList::OverlayLayer::Panel);
    auto rect = [&](Rect r, float radius, Vec4 fill, Vec4 border = {}, float stroke = 0.f,
                    Vec4 shadow = {}, float blur = 0.f, float offsetY = 0.f) {
        out.uiOverlayRects.push_back(makeRectCmd(c, r, radius, fill, border, stroke, shadow, blur, offsetY));
    };
    rect({0, 0, vpW_, vpH_}, 0, background);
    rect({0, Metrics::kToolbarHeight, vpW_, 0.5f}, 0,
         dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.08f * alpha) : Vec4::hex(0xf4f4f4, alpha));
    if (bar_.lights.visible) {
        const Rect lightGroup{bar_.lights.offsetX, bar_.lights.offsetY,
                              2.f * bar_.lights.spacing + bar_.lights.diameter, bar_.lights.diameter};
        drawTrafficLights(c, out, bar_.lights, lightGroup.inset(-5.f).contains(mouse_), privateLockTrafficPress_);
    }
    // Exact Swift PrivateWindowLockOverlayView geometry:
    // contentArea = [0..vpW_] x [52.5..vpH_], title centerY = contentArea.centerY - 5
    const float x = vpW_ * 0.5f;
    const float y = (vpH_ + Metrics::kToolbarHeight + 0.5f) * 0.5f - 5.f;
    const float scale = 0.96f + 0.04f * entrance;
    auto scaled = [&](Rect r) { return Rect{x + (r.x - x) * scale, y + (r.y - y) * scale, r.w * scale, r.h * scale}; };
    const Rect lock = scaled({x - 27.f, y - 123.f, 54.f, 76.f});
    {
        ImageStyle st;
        st.layer = ImageLayer::Overlay;
        st.scale = ImageScale::Stretch;
        st.tint = Vec4{glyphTint.x, glyphTint.y, glyphTint.z, 1.f};
        st.opacity = glyphTint.w;
        out.drawImage(lockedPadlockArtwork(), lock, st);
    }
    // Circular Touch ID badge (36x36, cornerRadius 18) overlaps padlock at (trailing - 14, bottom - 24)
    // Seamless background-colored circular cutout (3.0pt clean moat around 30x30pt Touch ID fingerprint, zero dark halo)
    privateLockBadge_ = scaled({x + 13.f, y - 71.f, 36.f, 36.f});
    privateLockAction_ = scaled({x - 110.f, y + 57.f, 220.f, 28.f});
    if (!privatePasswordMode_) {
        const Vec4 badge = Vec4::hex(dark ? 0x1e1e1e : 0xffffff, alpha);
        rect(privateLockBadge_, privateLockBadge_.w * 0.5f, badge);
        const bool liveEmbeddedAuth = privateLocked_ && privateAuthCaps_.embeddedViewSupported && deviceAuthPending();
        if (liveEmbeddedAuth) {
            setEmbeddedAuthView(privateLockBadge_.inset(3.f * scale));
        } else {
            if (privateAuthCaps_.biometryLabel == "Touch ID" || privateAuthCaps_.biometryLabel.empty()) {
                float pulse = (deviceAuthPending() && !prefersReducedMotion())
                    ? (0.79f + 0.21f * std::cos(time_ * 3.3f)) : 1.f;
                ImageStyle fst;
                fst.layer = ImageLayer::Overlay;
                fst.scale = ImageScale::Fit;
                fst.tint = Vec4::hex(0xff335a);
                fst.opacity = alpha * entrance * pulse;
                // touchIdFingerprintArtwork outer ridges span 37.38/42 of canvas -> 33.6pt canvas = 30.0pt (60px @ 2x) exact ridges!
                out.drawImage(touchIdFingerprintArtwork(), privateLockBadge_.inset(1.2f * scale), fst);
            } else {
                putTextCmd(c, out, "sf:person.crop.circle", privateLockBadge_.center().x, privateLockBadge_.center().y,
                           24.f * scale, FontWeight::Regular, Vec4::hex(0xff335a, alpha * entrance), 1, 2);
            }
        }
    } else if (privateAuthCaps_.embeddedViewSupported) {
        setEmbeddedAuthView(std::nullopt);
    }
    putTextCmd(c, out, "Private Browsing Is Locked", x, y, 22.f * scale, FontWeight::Bold, ink, 1, 2);
    const auto name = privateAuthCaps_.currentUserDisplayName;
    const std::string user = name.empty() ? "the current user" : "the user “" + name + "”";
    const std::string method = privateAuthCaps_.biometryLabel.empty() ? "Touch ID" : privateAuthCaps_.biometryLabel;
    const std::string subtitle = privatePasswordMode_
        ? "Enter the password for " + user + " to view locked tabs."
        : method + " or enter the password for " + user + " to view locked tabs.";
    putTextCmd(c, out, subtitle, x, y + 29.f * scale, 16.f * scale, FontWeight::Regular, ink, 1, 2, {32, 0, vpW_ - 64, vpH_});

    if (privateLocked_) {
        if (privatePasswordMode_ && privateAuthCaps_.inlinePasswordVerification) {
            privatePassword_.frame = {privateLockAction_.x, privateLockAction_.y + 1.f, privateLockAction_.w, 26.f};
            privatePassword_.config.fillColor = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.08f) : Vec4::hex(0xffffff);
            privatePassword_.config.borderColor = dark ? Vec4::rgba(1.f, 1.f, 1.f, 0.22f) : Vec4::rgba(0.f, 0.f, 0.f, 0.20f);
            privatePassword_.config.borderWidth = 1.f;
            if (privateLockFocused_ && !passwordVerificationPending() && !privatePassword_.state().focused)
                privatePassword_.focus();
            if (privatePasswordShake_ > 0 && !prefersReducedMotion())
                privatePassword_.frame.x += std::sin((.36f - privatePasswordShake_) * 70.f) * 10.f * privatePasswordShake_ / .36f;
            privatePassword_.draw(c, out, renderer);
        } else {
            const DrawList::ScopedOverlayGroup actionGroup(out, DrawList::OverlayLayer::Panel);
            const auto lockState = glassPress_.button(c, privateLockAction_, privateLockPasswordPressed_);
            const Vec2 lockOff = (lockState.enabled && c.windowActive) ? lockState.offset : Vec2{};
            drawGlassButtonFace(c, out, privateLockAction_, lockState, true, {}, {}, alpha * entrance);
            putTextCmd(c, out, "Use Password...", privateLockAction_.center().x + lockOff.x, privateLockAction_.center().y + lockOff.y,
                       13.f * scale, FontWeight::Medium, ink, 1, 2);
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
    if (bar_.lights.visible) {
        const Rect lightGroup{bar_.lights.offsetX, bar_.lights.offsetY,
                              2.f * bar_.lights.spacing + bar_.lights.diameter, bar_.lights.diameter};
        drawTrafficLights(c,out,bar_.lights,lightGroup.inset(-5.f).contains(c.mouse),privateLockTrafficPress_,true);
    }
}
} // namespace safarium
