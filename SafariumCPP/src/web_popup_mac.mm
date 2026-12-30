#import <AppKit/AppKit.h>
#include "web_popup_mac.hpp"
#include "cef_surface_mac.hpp"
#include "include/cef_parser.h"
#include <algorithm>

@interface SafariumWebPopup : NSWindow <NSWindowDelegate>
@property(nonatomic, assign) CefBrowser* browser;
@end

@implementation SafariumWebPopup
- (BOOL)windowShouldClose:(NSWindow*)sender {
    return !_browser || _browser->GetHost()->TryCloseBrowser();
}
@end

namespace safarium {
namespace {
class WebPopupClient final : public CefClient, public CefLifeSpanHandler, public CefDisplayHandler {
public:
    WebPopupClient(CefWindowInfo& info, const CefPopupFeatures& features,
                   const std::shared_ptr<WebPopups>& owner, std::atomic<int>& outstanding)
        : owner_(owner), outstanding_(outstanding) {
        const auto screen = NSScreen.mainScreen.visibleFrame;
        int w = std::clamp(features.widthSet ? features.width : 500, 300, std::max(300, int(screen.size.width)));
        int h = std::clamp(features.heightSet ? features.height : 640, 200, std::max(200, int(screen.size.height)-40));
        window_ = [[SafariumWebPopup alloc] initWithContentRect:NSMakeRect(0, 0, w, h)
            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable
            backing:NSBackingStoreBuffered defer:NO];
        window_.releasedWhenClosed = NO;
        window_.delegate = window_;
        [window_ center];
        info = CefWindowInfo();
        info.SetAsChild((__bridge void*)window_.contentView, CefRect(0, 0, w, h));
        ++outstanding_;
    }
    ~WebPopupClient() override {
        if (!created_) --outstanding_; // Creation aborted before OnAfterCreated.
    }
    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
    CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }

    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
        created_ = true;
        auto owner = owner_.lock();
        if (!owner) {
            browser->GetHost()->CloseBrowser(true);
            return;
        }
        owner->push_back(browser);
        window_.browser = browser.get();
        NSView* view = (__bridge NSView*)browser->GetHost()->GetWindowHandle();
        view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
#ifndef SAFARIUM_HEADLESS_TESTS
        [window_ makeKeyAndOrderFront:nil];
        [window_ makeFirstResponder:view];
#endif
    }

    void OnAddressChange(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, const CefString& url) override {
        if (!frame->IsMain()) return;
        CefURLParts parts;
        window_.title = CefParseURL(url, parts) && parts.host.length
            ? [NSString stringWithUTF8String:CefString(&parts.origin).ToString().c_str()] : @"Safarium";
    }

    bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int, const CefString&,
                       const CefString&, WindowOpenDisposition, bool, const CefPopupFeatures&,
                       CefWindowInfo&, CefRefPtr<CefClient>&, CefBrowserSettings&,
                       CefRefPtr<CefDictionaryValue>&, bool*) override { return true; }

    bool DoClose(CefRefPtr<CefBrowser> browser) override {
        // Detach before CEF closes the child. The host window stays retained
        // until OnBeforeClose, even when JavaScript closes a hidden popup.
        return detachMacNativeTabContainerFromWindow(0, browser->GetHost()->GetWindowHandle());
    }

    void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
        window_.browser = nullptr;
        window_.delegate = nil;
        [window_ close];
        window_ = nil;
        if (auto owner = owner_.lock()) std::erase(*owner, browser);
        --outstanding_;
    }

private:
    SafariumWebPopup* window_;
    std::weak_ptr<WebPopups> owner_;
    std::atomic<int>& outstanding_;
    bool created_ = false;
    IMPLEMENT_REFCOUNTING(WebPopupClient);
};
}

CefRefPtr<CefClient> createWebPopup(CefWindowInfo& info, const CefPopupFeatures& features,
                                    const std::shared_ptr<WebPopups>& owner, std::atomic<int>& outstanding) {
    return new WebPopupClient(info, features, owner, outstanding);
}
}
