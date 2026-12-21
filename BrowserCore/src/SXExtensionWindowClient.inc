// Shared default client for extension-created tabs and popouts.
namespace {

static void SXHideRogueWindow(CefRefPtr<CefBrowser> browser) {
  if (!browser || !browser->GetHost()) return;
  NSView *v = CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle());
  if (v && v.window) {
    NSWindow *w = v.window;
    SXLockWindowPermanentlyHidden(w);
    dispatch_async(dispatch_get_main_queue(), ^{
      SXLockWindowPermanentlyHidden(w);
    });
  }
}

/// Traps ANY unexpected Chrome-style top-level browser window (for example from
/// `chrome.runtime.openOptionsPage()`, extension service worker `chrome.tabs.create()`,
/// or Chrome UI popups), immediately hides & closes the rogue Chrome window, and
/// routes the target URL into a native Safarium tab via `SXEngineRuntimeRequestNewTabNotification`.
class SXRogueChromeWindowTrapClient : public CefClient,
                                      public CefLifeSpanHandler,
                                      public CefDisplayHandler,
                                      public CefRequestHandler {
 public:
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }

  void HideAndCloseRogueBrowser(CefRefPtr<CefBrowser> browser, const std::string& urlStr) {
    CEF_REQUIRE_UI_THREAD();
    if (!browser) return;
    if (urlStr.rfind("devtools://", 0) == 0) {
      return;
    }
    int bid = browser->GetIdentifier();
    if (getenv("SAFARIUM_CEF_DEBUG")) {
      fprintf(stderr, "[RogueChromeTrap] bid=%d url=%s\n", bid, urlStr.c_str());
      fflush(stderr);
    }

    // Remember the size Chrome gave the window (chrome.windows.create width/height) before hiding moves it
    // offscreen at 100x100: an extension popout is re-created at that size.
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (!window_sizes_.count(bid) && browser->GetHost()) {
        NSView *v = CAST_CEF_WINDOW_HANDLE_TO_NSVIEW(browser->GetHost()->GetWindowHandle());
        NSSize size = v.window ? [v.window contentRectForFrameRect:v.window.frame].size : NSZeroSize;
        if (size.width > 120 && size.height > 120) window_sizes_[bid] = size;
      }
    }

    // Hide the rogue NSWindow immediately so zero raw Chrome frames ever flash on screen.
    SXHideRogueWindow(browser);

    bool shouldForward = false;
    if (!urlStr.empty() && urlStr != "about:blank") {
      std::lock_guard<std::mutex> lock(mu_);
      if (forwarded_ids_.insert(bid).second) {
        shouldForward = true;
      }
    }

    if (shouldForward) {
      NSString *nsStr = [NSString stringWithUTF8String:urlStr.c_str()];
      NSURL *url = nsStr.length > 0 ? [NSURL URLWithString:nsStr] : nil;
      // An extension's own page in a small window is `chrome.windows.create({type: 'popup'})` (Bitwarden's item
      // pop-out, password generator, ...): open it as Safarium's native extension popout window. It used to be
      // forwarded as a tab request, which never showed up, so the extension's pop-out buttons did nothing.
      NSSize size = NSZeroSize;
      {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = window_sizes_.find(bid);
        if (it != window_sizes_.end()) size = it->second;
      }
      bool isExtensionPage = [url.scheme isEqualToString:@"chrome-extension"] && url.host.length > 0;
      bool looksLikePopout = size.width > 0 && size.width <= 900;
      if (getenv("SAFARIUM_CEF_DEBUG")) {
        fprintf(stderr, "[RogueChromeTrap] forward bid=%d ext=%d size=%.0fx%.0f\n", bid, isExtensionPage ? 1 : 0,
                size.width, size.height);
        fflush(stderr);
      }
      if (url && isExtensionPage && looksLikePopout) {
        NSString *extId = url.host;
        CGFloat w = size.width, h = size.height;
        dispatch_async(dispatch_get_main_queue(), ^{
          [[SXExtensionManager sharedManager] openPopoutWindowForExtensionID:extId
                                                                         url:url
                                                                       width:w
                                                                      height:h
                                                                        left:-1
                                                                         top:-1];
        });
      } else if (url) {
        dispatch_async(dispatch_get_main_queue(), ^{
          [[SXEngineRuntime sharedRuntime] postNewTabRequestForURL:url];
        });
      }
      if (browser->GetHost()) {
        browser->GetHost()->CloseBrowser(true);
      }
    }
  }

  void ForceCloseIfStillAlive(CefRefPtr<CefBrowser> browser) {
    CEF_REQUIRE_UI_THREAD();
    if (!browser || !browser->GetHost()) return;
    SXHideRogueWindow(browser);
    browser->GetHost()->CloseBrowser(true);
  }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    CEF_REQUIRE_UI_THREAD();
    [[SXEngineRuntime sharedRuntime] noteBrowserCreated];
    if (!browser) return;
    std::string urlStr;
    if (browser->GetMainFrame()) {
      urlStr = browser->GetMainFrame()->GetURL().ToString();
    }
    HideAndCloseRogueBrowser(browser, urlStr);
    // Safety net: if a rogue Chrome browser stays at about:blank and never triggers
    // OnBeforeBrowse/OnAddressChange, close it automatically within 800ms.
    if (urlStr.empty() || urlStr == "about:blank") {
      CefRefPtr<SXRogueChromeWindowTrapClient> selfRef(this);
      CefPostDelayedTask(
          TID_UI,
          CefCreateClosureTask(base::BindOnce(
              &SXRogueChromeWindowTrapClient::ForceCloseIfStillAlive, selfRef,
              browser)),
          800);
    }
  }

  bool OnBeforeBrowse(CefRefPtr<CefBrowser> browser,
                      CefRefPtr<CefFrame> frame,
                      CefRefPtr<CefRequest> request,
                      bool user_gesture,
                      bool is_redirect) override {
    CEF_REQUIRE_UI_THREAD();
    if (!frame || !frame->IsMain() || !request) return false;
    std::string urlStr = request->GetURL().ToString();
    if (!urlStr.empty() && urlStr != "about:blank") {
      HideAndCloseRogueBrowser(browser, urlStr);
      return true;  // Cancel load in rogue Chrome window.
    }
    return false;
  }

  bool OnOpenURLFromTab(CefRefPtr<CefBrowser> browser,
                        CefRefPtr<CefFrame> frame,
                        const CefString& target_url,
                        WindowOpenDisposition target_disposition,
                        bool user_gesture) override {
    CEF_REQUIRE_UI_THREAD();
    std::string urlStr = target_url.ToString();
    if (!urlStr.empty() && urlStr != "about:blank") {
      HideAndCloseRogueBrowser(browser, urlStr);
      return true;
    }
    return false;
  }

  void OnAddressChange(CefRefPtr<CefBrowser> browser,
                       CefRefPtr<CefFrame> frame,
                       const CefString& url) override {
    CEF_REQUIRE_UI_THREAD();
    if (!frame || !frame->IsMain()) return;
    HideAndCloseRogueBrowser(browser, url.ToString());
  }

  bool OnBeforePopup(CefRefPtr<CefBrowser> browser,
                     CefRefPtr<CefFrame> frame,
                     int popup_id,
                     const CefString& target_url,
                     const CefString& target_frame_name,
                     WindowOpenDisposition target_disposition,
                     bool user_gesture,
                     const CefPopupFeatures& popupFeatures,
                     CefWindowInfo& windowInfo,
                     CefRefPtr<CefClient>& client,
                     CefBrowserSettings& settings,
                     CefRefPtr<CefDictionaryValue>& extra_info,
                     bool* no_javascript_access) override {
    CEF_REQUIRE_UI_THREAD();
    std::string urlStr = target_url.ToString();
    if (!urlStr.empty()) {
      NSString *nsStr = [NSString stringWithUTF8String:urlStr.c_str()];
      NSURL *url = nsStr.length > 0 ? [NSURL URLWithString:nsStr] : nil;
      if (url) {
        dispatch_async(dispatch_get_main_queue(), ^{
          [[SXEngineRuntime sharedRuntime] postNewTabRequestForURL:url];
        });
      }
    }
    return true;
  }

  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
    CEF_REQUIRE_UI_THREAD();
    [[SXEngineRuntime sharedRuntime] noteBrowserClosed];
    if (!browser) return;
    std::lock_guard<std::mutex> lock(mu_);
    forwarded_ids_.erase(browser->GetIdentifier());
    window_sizes_.erase(browser->GetIdentifier());
  }

 private:
  std::mutex mu_;
  std::unordered_set<int> forwarded_ids_;
  std::unordered_map<int, NSSize> window_sizes_;
  IMPLEMENT_REFCOUNTING(SXRogueChromeWindowTrapClient);
};

}  // namespace
