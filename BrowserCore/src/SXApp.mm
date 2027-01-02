// SXApp.mm
// Browser-process CefApp implementation with strict anti-guardrail compliance
// and native AppKit message-pump integration.

#import "SXApp.h"
#import "SXExtensionManager.h"
#import "SXInternal.h"
#import "SXMediaTranscodeServer.h"
#import "SXPrivacyEngine.h"

#include <unordered_map>

#include "include/base/cef_callback.h"
#include "include/cef_client.h"
#include "include/cef_display_handler.h"
#include "include/cef_life_span_handler.h"
#include "include/cef_request_handler.h"
#include "include/cef_task.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_helpers.h"

#import <AppKit/AppKit.h>
#import <CoreImage/CoreImage.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#include <atomic>
#include <mutex>
#include <unordered_set>

#include "SXNativeWindowDialogs.inc"

#include "SXExtensionWindowClient.inc"

void SXBrowserApp::OnBeforeCommandLineProcessing(
    const CefString& process_type,
    CefRefPtr<CefCommandLine> command_line) {
  // Only adjust switches for the main browser process.
  if (!process_type.empty()) {
    return;
  }

  // STRICT ANTI-GUARDRAIL & REAL-BROWSER COMPLIANCE:
  // - Never add --enable-automation, --headless, or --remote-debugging-port.
  // - Preserve Chromium's genuine User-Agent, Sec-CH-UA Client Hints, and TLS/HTTP2 stack.
  // - Avoid macOS Keychain modal password prompt during local ad-hoc signed runs
  //   unless SAFARIUM_USE_SYSTEM_KEYCHAIN=1 is explicitly set.
  const char* useSystemKeychain = getenv("SAFARIUM_USE_SYSTEM_KEYCHAIN");
  if (!useSystemKeychain || strcmp(useSystemKeychain, "1") != 0) {
    command_line->AppendSwitch("use-mock-keychain");
  }

  // Ensure smooth scrolling & hardware acceleration are active on Apple Silicon.
  command_line->AppendSwitch("enable-smooth-scrolling");
  // Chromium hides a page as soon as its window is occluded and drops its surface, so every return from a Space
  // switch (video fullscreen, another app's fullscreen, Mission Control) showed white until the page repainted.
  // Trade-off: a page in a covered window keeps running like a visible one (as warm background tabs already do).
  // CEF's WasHidden doesn't hide a windowed page (visibilityState stays "visible"), and real hiding drops the
  // surface again, so there is no cheaper delayed variant.
  command_line->AppendSwitch("disable-backgrounding-occluded-windows");
  if (getenv("SAFARIUM_SCROLL_DEBUG")) {
    command_line->AppendSwitch("disable-renderer-backgrounding");
  }
  // Allow native AppKit NSGlassEffectView video HUD buttons to call HTMLMediaElement.play() reliably.
  command_line->AppendSwitchWithValue("autoplay-policy", "no-user-gesture-required");

  // Enforce Safari-grade process-per-tab / strict site & origin isolation so each website
  // (e.g. reddit.com, google.com) runs in its own dedicated OS renderer process in Activity Monitor.
  command_line->AppendSwitch("site-per-process");
  command_line->AppendSwitch("origin-keyed-processes-by-default");

  // Keep Chromium BackForwardCache + PaintHolding (same-origin AND cross-origin) + Prerender2 active
  // for zero-flash Back/Forward, Speculation Rules prerender/prefetch, and link navigations,
  // enable ThirdPartyStoragePartitioning + PartitionedCookies, and opt into V8CompileHints.
  // Note: Do NOT enable experimental BlinkGeometryMapperViewportFastPath (breaks cull-rect /
  // IntersectionObserver / content-visibility on virtualized feeds like Reddit with html border-top)
  // and do NOT pass experimental V8 --future/--minor-ms/high-priority JIT thread overrides that
  // starve Viz raster/compositor threads during heavy infinite-scroll sessions.
  command_line->AppendSwitchWithValue("enable-features", "BackForwardCache:enable_same_site/true/all_extensions_allowed/true/TimeToLiveInBackForwardCacheInSeconds/600,BackForwardCacheMemoryControls,AllowPageWithIDBConnectionInBFCache,PaintHolding,PaintHoldingCrossOrigin,Prerender2,ThirdPartyStoragePartitioning,PartitionedCookies,OverscrollEffectOnNonRootScrollers,ElasticOverscrollBackgroundPaintLocationFix,ElasticOverscrollUseEventDeltaForAxisSelection,V8CompileHints");

  // Disable Privacy Sandbox / Topics / FLEDGE / Attribution Reporting telemetry while keeping
  // Private State Tokens (TrustTokens) enabled so Incognito anti-fraud checks (Google/Cloudflare) avoid CAPTCHAs.
  // FedCm: Chromium's FedCM account chooser (IdentityDialogController::TrySetAccountView) reads
  // the tab's TabFeatures, which CEF Alloy-style browsers never create -> SIGSEGV at 0x8 in the
  // browser process whenever a site's "Sign in with Google" One Tap reaches the accounts dialog.
  // Safari has no FedCM either; with the API hidden (disable-blink-features) Google Identity
  // Services and other IdPs fall back to their iframe / popup flows.
  command_line->AppendSwitchWithValue("disable-features", "PrivacySandboxAdsAPIsOverride,BrowsingTopics,InterestGroupStorage,Fledge,AttributionReportingCrossAppWeb,ConversionMeasurement,OptimizationHints,InterestFeedContentSuggestions,FedCm,PictureInPicture,DocumentPictureInPictureAPI,AutoPictureInPicture,BrowserInitiatedAutomaticPictureInPicture");
  // Web Share has no share sheet behind it in this embedding: navigator.share() never settled, so share buttons
  // on sites (YouTube, news) silently did nothing. Hidden, sites fall back to their own copy-link / share menus.
  // Document Picture-in-Picture likewise has no window behind it here (requestWindow() rejects with an internal
  // error), so sites that feature-detect it (Meet, players' mini views) broke instead of using video PiP.
  command_line->AppendSwitchWithValue("disable-blink-features", "FedCm,WebShare,DocumentPictureInPictureAPI,DocumentPictureInPicture,PictureInPicture,AutoPictureInPicture");

  // Disable Chromium's built-in macOS HistorySwiper / HistoryOverlayView (circular Back/Forward arrows);
  // Safarium's native AppKit SwipeNavigationController handles 120Hz Safari page-slide gestures exclusively.
  command_line->AppendSwitchWithValue("overscroll-history-navigation", "0");

  // Disable Chrome's first-run / welcome promos and unused component-updater/telemetry pings.
  command_line->AppendSwitch("no-first-run");
  command_line->AppendSwitch("no-default-browser-check");
  command_line->AppendSwitch("disable-component-update");
  command_line->AppendSwitch("disable-domain-reliability");

  // Load persisted MV3 extensions from ~/Library/Application Support/Safarium/Profile/SafariumExtensions/
  NSArray<NSString *> *extDirs = [[SXEngineRuntime sharedRuntime] startupExtensionDirectories];
  if (extDirs.count > 0) {
    NSString *joined = [extDirs componentsJoinedByString:@","];
    command_line->AppendSwitchWithValue("load-extension", CefString(joined.UTF8String));
  }
}

void SXBrowserApp::OnContextInitialized() {
  SXInstallStealthWindowBlocker();
  SXMediaTranscodeServer::Shared().Start();
  if (NSThread.isMainThread) {
    [[SXEngineRuntime sharedRuntime] markContextInitialized];
  } else {
    dispatch_async(dispatch_get_main_queue(), ^{
      [[SXEngineRuntime sharedRuntime] markContextInitialized];
    });
  }
}

void SXBrowserApp::OnBeforeChildProcessLaunch(
    CefRefPtr<CefCommandLine> command_line) {
  auto& srv = SXMediaTranscodeServer::Shared();
  if (!srv.IsRunning()) {
    srv.Start();
  }
  if (srv.IsRunning() && srv.Port() > 0) {
    command_line->AppendSwitchWithValue("sx-media-proxy-port", std::to_string(srv.Port()));
    command_line->AppendSwitchWithValue("sx-media-proxy-token", srv.Token());
  }

  // Deliver the live privacy policy synchronously to every newly spawned renderer subprocess
  // so document-start anti-fingerprinting never races async IPC on cross-origin process swaps.
  if (command_line && command_line->GetSwitchValue("type").ToString() == "renderer") {
    auto snap = sx::privacy::SXPrivacyEngine::Shared().Snapshot();
    if (snap) {
      command_line->AppendSwitchWithValue("sx-privacy-fp", snap->advanced_fingerprint ? "1" : "0");
      command_line->AppendSwitchWithValue("sx-privacy-scope", std::to_string(snap->advanced_fingerprint_scope));
      command_line->AppendSwitchWithValue("sx-privacy-gpc", snap->global_privacy_control ? "1" : "0");
      command_line->AppendSwitchWithValue("sx-privacy-level", std::to_string(snap->protection_level));
      command_line->AppendSwitchWithValue("sx-privacy-cb-default", std::to_string(snap->content_blockers_default));
      command_line->AppendSwitchWithValue("sx-privacy-mic-default", std::to_string(snap->microphone_default));
      command_line->AppendSwitchWithValue("sx-privacy-cam-default", std::to_string(snap->camera_default));
      command_line->AppendSwitchWithValue("sx-privacy-salt",
                                          sx::privacy::SXPrivacyEngine::Shared().NormalSessionSalt());
      auto appendHostSet = [&](const char* sw, const std::unordered_set<std::string>& hosts) {
        if (hosts.empty()) return;
        std::string joined;
        for (const auto& h : hosts) {
          if (joined.size() + h.size() + 1 > 4096) break;
          if (!joined.empty()) joined.push_back(',');
          joined += h;
        }
        if (!joined.empty()) {
          command_line->AppendSwitchWithValue(sw, joined);
        }
      };
      appendHostSet("sx-privacy-disabled-hosts", snap->content_blockers_disabled_hosts);
      appendHostSet("sx-privacy-enabled-hosts", snap->content_blockers_enabled_hosts);
      appendHostSet("sx-privacy-mic-allowed-hosts", snap->microphone_allowed_hosts);
      appendHostSet("sx-privacy-cam-allowed-hosts", snap->camera_allowed_hosts);
    }

    // Pass localized extension display names to sandboxed renderer subprocesses (where Seatbelt blocks
    // reading Profile/SafariumExtensions/registry.json) so Activity Monitor shows "<Ext> Web Extension".
    NSArray<SXExtensionItem *> *installedExts = [[SXExtensionManager sharedManager] installedExtensions];
    if (installedExts.count > 0) {
      std::string extMap;
      for (SXExtensionItem *item in installedExts) {
        if (item.extensionID.length == 0 || item.name.length == 0) continue;
        NSString *cleanName = [[item.name stringByReplacingOccurrencesOfString:@";" withString:@" "]
            stringByReplacingOccurrencesOfString:@"=" withString:@" "];
        std::string entry = std::string(item.extensionID.lowercaseString.UTF8String) + "=" +
                            std::string(cleanName.UTF8String);
        if (extMap.size() + entry.size() + 1 > 4096) break;
        if (!extMap.empty()) extMap.push_back(';');
        extMap += entry;
      }
      if (!extMap.empty()) {
        command_line->AppendSwitchWithValue("sx-ext-names", extMap);
      }
    }
  }
}

void SXBrowserApp::OnScheduleMessagePumpWork(int64_t delay_ms) {
  [[SXEngineRuntime sharedRuntime] scheduleMessagePumpWorkWithDelayMs:delay_ms];
}

bool SXBrowserApp::OnAlreadyRunningAppRelaunch(
    CefRefPtr<CefCommandLine> command_line,
    const CefString& current_directory) {
  dispatch_async(dispatch_get_main_queue(), ^{
    [NSApp activateIgnoringOtherApps:YES];
  });
  return true;
}

CefRefPtr<CefClient> SXBrowserApp::GetDefaultClient() {
  if (getenv("SAFARIUM_CEF_DEBUG")) {
    fprintf(stderr, "[SXApp] GetDefaultClient() invoked\n");
    fflush(stderr);
  }
  if (!default_client_) {
    default_client_ = new SXRogueChromeWindowTrapClient();
  }
  return default_client_;
}
