#include "web_engine.hpp"
#include "SXPrivacyEngine.h"
#include "browser_settings.hpp"
#include "json_lite.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif

#include "include/cef_app.h"
#include "include/cef_task.h"
#include "include/cef_browser.h"
#include "include/cef_client.h"
#include "include/cef_context_menu_handler.h"
#include "include/cef_dialog_handler.h"
#include "include/cef_display_handler.h"
#include "include/cef_download_handler.h"
#include "include/cef_jsdialog_handler.h"
#include "include/cef_find_handler.h"
#include "include/cef_life_span_handler.h"
#include "include/cef_load_handler.h"
#include "include/cef_render_handler.h"
#include "include/cef_request_handler.h"
#include "include/cef_resource_handler.h"
#include "include/cef_resource_request_handler.h"
#ifdef __APPLE__
#include "include/wrapper/cef_library_loader.h"
#endif

namespace safarium {

namespace {

// A tab can be closed while asynchronous CreateBrowser is still pending.
// Let Chromium finish OnAfterCreated before tearing down the new browser.
class CloseCreatedBrowser final : public CefTask {
    CefRefPtr<CefBrowser> browser_;
public:
    explicit CloseCreatedBrowser(CefRefPtr<CefBrowser> browser) : browser_(std::move(browser)) {}
    void Execute() override {
        if (browser_->IsValid()) browser_->GetHost()->CloseBrowser(true);
    }
    IMPLEMENT_REFCOUNTING(CloseCreatedBrowser);
};

struct EnginePrivacyConfig {
    std::mutex mu;
    PrivacyEngine* privacy = nullptr;
    std::string downloadsDir;
    BrowserSettingsData settings;
    CefRefPtr<CefRequestContext> privateContext;
};

EnginePrivacyConfig& engineConfig() {
    static EnginePrivacyConfig cfg;
    return cfg;
}

class SafariumCefApp : public CefApp, public CefBrowserProcessHandler {
public:
    CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }

    void OnBeforeCommandLineProcessing(const CefString& process_type,
                                       CefRefPtr<CefCommandLine> command_line) override {
        if (process_type.empty()) {
#ifdef __APPLE__
            command_line->AppendSwitch("use-mock-keychain");
#endif
            command_line->AppendSwitch("no-first-run");
            command_line->AppendSwitch("no-default-browser-check");
            command_line->AppendSwitch("disable-component-update");
            command_line->AppendSwitch("disable-domain-reliability");
            command_line->AppendSwitchWithValue("disable-features", "PrivacySandboxAdsAPIsOverride,BrowsingTopics,InterestGroupStorage,Fledge,AttributionReportingCrossAppWeb,ConversionMeasurement,OptimizationHints,InterestFeedContentSuggestions,FedCm");
            command_line->AppendSwitchWithValue("disable-blink-features", "FedCm,WebShare,DocumentPictureInPictureAPI");
            // Load persisted MV3 extensions so chrome-extension://<id>/ popups get full chrome.* APIs
            std::string regPath = BrowserSettingsStore::appSupportDir() + "/Profile/SafariumExtensions/registry.json";
            Json reg;
            if (Json::loadFile(regPath, reg) && reg.isArray()) {
                std::string joined;
                for (const auto& item : reg.aval) {
                    if (!item.isObject()) continue;
                    if (!item.get("enabled").asBool(true)) continue;
                    std::string ep = item.get("path").asString();
                    if (!ep.empty() && std::filesystem::exists(ep + "/manifest.json")) {
                        if (!joined.empty()) joined += ",";
                        joined += ep;
                    }
                }
                if (!joined.empty()) {
                    command_line->AppendSwitchWithValue("load-extension", joined);
                }
            }
        }
    }

private:
    IMPLEMENT_REFCOUNTING(SafariumCefApp);
};

class SXSurrogateJSResourceHandler : public CefResourceHandler {
 public:
  explicit SXSurrogateJSResourceHandler(const char* scriptBody)
      : body_(scriptBody ? scriptBody : "") {}

  bool Open(CefRefPtr<CefRequest> request,
            bool& handle_request,
            CefRefPtr<CefCallback> callback) override {
    (void)request;
    (void)callback;
    handle_request = true;
    return true;
  }

  void GetResponseHeaders(CefRefPtr<CefResponse> response,
                          int64_t& response_length,
                          CefString& redirectUrl) override {
    (void)redirectUrl;
    if (response) {
      response->SetStatus(200);
      response->SetStatusText("OK");
      response->SetMimeType("application/javascript");
      CefResponse::HeaderMap headers;
      headers.emplace("Content-Type", "application/javascript; charset=utf-8");
      headers.emplace("Access-Control-Allow-Origin", "*");
      headers.emplace("Cross-Origin-Resource-Policy", "cross-origin");
      headers.emplace("Cache-Control", "no-store");
      response->SetHeaderMap(headers);
    }
    response_length = static_cast<int64_t>(body_.size());
  }

  bool Read(void* data_out,
            int bytes_to_read,
            int& bytes_read,
            CefRefPtr<CefResourceReadCallback> callback) override {
    (void)callback;
    if (!data_out || bytes_to_read <= 0 || offset_ >= body_.size()) {
      bytes_read = 0;
      return false;
    }
    size_t remaining = body_.size() - offset_;
    size_t to_copy = std::min(static_cast<size_t>(bytes_to_read), remaining);
    std::memcpy(data_out, body_.data() + offset_, to_copy);
    offset_ += to_copy;
    bytes_read = static_cast<int>(to_copy);
    return true;
  }

  void Cancel() override {}

 private:
  std::string body_;
  size_t offset_ = 0;
  IMPLEMENT_REFCOUNTING(SXSurrogateJSResourceHandler);
};

class SafariumResourceRequestHandler : public CefResourceRequestHandler {
public:
    SafariumResourceRequestHandler(std::string pageHost, bool isPrivate)
        : pageHost_(std::move(pageHost)), private_(isPrivate) {}

    CefRefPtr<CefResourceHandler> GetResourceHandler(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                                     CefRefPtr<CefRequest> request) override {
        if (surrogate_ && request && request->GetURL().ToString() == surrogateUrl_)
            return new SXSurrogateJSResourceHandler(surrogate_);
        return nullptr;
    }

    ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser> browser,
                                     CefRefPtr<CefFrame> frame,
                                     CefRefPtr<CefRequest> request,
                                     CefRefPtr<CefCallback> callback) override {
        using namespace sx::privacy;
        if (!request) return RV_CONTINUE;
        auto url = request->GetURL().ToString();
        auto scheme = ExtractSchemeFromURL(url);
        if (scheme != "http" && scheme != "https") return RV_CONTINUE;
        const auto host = ExtractHostFromURL(url);
        const bool main = request->GetResourceType() == RT_MAIN_FRAME;
        const auto page = NormalizeHost(main ? host : pageHost_);
        auto& cfg = engineConfig();
        PrivacyEngine* pe;
        PolicySnapshot policy;
        bool report;
        {
            std::lock_guard lock(cfg.mu);
            pe = cfg.privacy;
            const auto& settings = cfg.settings;
            auto site = settings.perSite.find(page);
            if (!pe || (site != settings.perSite.end() && !site->second.contentBlockers)) return RV_CONTINUE;
            policy.prevent_cross_site_tracking = settings.preventCrossSiteTracking;
            policy.https_only_mode = settings.upgradeToHTTPS;
            policy.strip_tracking_params = settings.stripTrackingParameters;
            report = !private_ && settings.enablePrivacyReport;
        }
        auto& engine = SXPrivacyEngine::Shared();
        if (main) {
            auto cleaned = pe->sanitizeURL(url, policy.https_only_mode, policy.strip_tracking_params, report, private_);
            if (cleaned != url) request->SetURL(cleaned);
        } else if (policy.prevent_cross_site_tracking && !page.empty()) {
            auto match = engine.EvaluateSubresourceBlock(url, host, page, policy);
            if (match.matched) {
                if (report) pe->recordEvent("trackerBlocked", page, host, match.category, match.matched_domain);
                if (!match.is_surrogate_eligible) return RV_CANCEL;
                surrogate_ = engine.SurrogateScriptBody(engine.DetectSurrogateKind(url));
                surrogateUrl_ = url;
                if (!surrogate_) return RV_CANCEL;
            }
        }
        const auto ref = request->GetReferrerURL().ToString();
        if (policy.prevent_cross_site_tracking && !ref.empty() && !IsSameOriginURL(ref, url)) {
            auto current = request->GetReferrerPolicy();
            auto tracker = engine.ClassifyTrackerHost(host, policy.protection_level, false);
            if ((ExtractSchemeFromURL(ref) == "https" && scheme == "http") ||
                (tracker.matched && !engine.IsSameEntity(page, host, tracker.entity_domain)) ||
                current == REFERRER_POLICY_NO_REFERRER ||
                current == REFERRER_POLICY_CLEAR_REFERRER_ON_TRANSITION_CROSS_ORIGIN) {
                request->SetReferrer("", REFERRER_POLICY_NO_REFERRER);
            } else {
                request->SetReferrer(ExtractOriginFromURL(ref),
                    REFERRER_POLICY_ORIGIN_CLEAR_ON_TRANSITION_FROM_SECURE_TO_INSECURE);
            }
        }
        return RV_CONTINUE;
    }

private:
    std::string pageHost_;
    bool private_;
    const char* surrogate_ = nullptr;
    std::string surrogateUrl_;
    IMPLEMENT_REFCOUNTING(SafariumResourceRequestHandler);
};

class SafariumPdfCallback : public CefPdfPrintCallback {
public:
    explicit SafariumPdfCallback(std::function<void(const std::string&, bool)> cb)
        : cb_(std::move(cb)) {}
    void OnPdfPrintFinished(const CefString& path, bool ok) override {
        if (cb_) cb_(path.ToString(), ok);
    }
private:
    std::function<void(const std::string&, bool)> cb_;
    IMPLEMENT_REFCOUNTING(SafariumPdfCallback);
};

class FaviconDownload final : public CefDownloadImageCallback {
public:
    using Handler = std::function<void(const std::vector<uint8_t>&)>;
    FaviconDownload(CefRefPtr<CefBrowser> browser, std::vector<CefString> urls, Handler handler)
        : browser_(browser), urls_(std::move(urls)), handler_(std::move(handler)) {}

    void next() {
        if (index_ < urls_.size() && browser_->IsValid())
            browser_->GetHost()->DownloadImage(urls_[index_++], true, 64, false, this);
    }

    void OnDownloadImageFinished(const CefString&, int, CefRefPtr<CefImage> image) override {
        if (!image || image->IsEmpty()) return next();
        int w = 0, h = 0;
        auto png = image->GetAsPNG(2.0f, true, w, h);
        if (!png || !png->GetSize()) png = image->GetAsPNG(1.0f, true, w, h);
        if (!png || !png->GetSize()) return next();
        std::vector<uint8_t> bytes(png->GetSize());
        png->GetData(bytes.data(), bytes.size(), 0);
        handler_(bytes);
    }
private:
    CefRefPtr<CefBrowser> browser_;
    std::vector<CefString> urls_;
    Handler handler_;
    size_t index_ = 0;
    IMPLEMENT_REFCOUNTING(FaviconDownload);
};

class SafariumCefClient : public CefClient,
                          public CefLifeSpanHandler,
                          public CefRenderHandler,
                          public CefDisplayHandler,
                          public CefLoadHandler,
                          public CefFindHandler,
                          public CefDownloadHandler,
                          public CefRequestHandler,
                          public CefContextMenuHandler,
                          public CefJSDialogHandler,
                          public CefDialogHandler {
public:
    SafariumCefClient(int widthPt, int heightPt, float scaleFactor, WebTabCallbacks cbs)
        : widthPt_(std::max(100, widthPt)),
          heightPt_(std::max(100, heightPt)),
          scaleFactor_(std::max(1.0f, scaleFactor)),
          darkMode_(cbs.initialDarkMode),
          private_(cbs.privateMode), callbacks_(std::move(cbs)) {}

    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
    CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
    CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
    CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
    CefRefPtr<CefFindHandler> GetFindHandler() override { return this; }
    CefRefPtr<CefDownloadHandler> GetDownloadHandler() override { return this; }
    CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
    CefRefPtr<CefContextMenuHandler> GetContextMenuHandler() override { return this; }
    CefRefPtr<CefJSDialogHandler> GetJSDialogHandler() override { return this; }
    CefRefPtr<CefDialogHandler> GetDialogHandler() override { return this; }

    void applyColorScheme(CefRefPtr<CefBrowser> b, bool dark) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            darkMode_ = dark;
        }
        if (!b || !b->GetHost()) return;
        CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
        CefRefPtr<CefListValue> features = CefListValue::Create();
        CefRefPtr<CefDictionaryValue> feat = CefDictionaryValue::Create();
        feat->SetString("name", "prefers-color-scheme");
        feat->SetString("value", dark ? "dark" : "light");
        features->SetDictionary(0, feat);
        params->SetList("features", features);
        b->GetHost()->ExecuteDevToolsMethod(0, "Emulation.setEmulatedMedia", params);
    }

    void respondToJsDialog(bool ok, const std::string& input) {
        CefRefPtr<CefJSDialogCallback> cb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cb = pendingJsDialog_;
            pendingJsDialog_ = nullptr;
        }
        if (cb) cb->Continue(ok, input);
    }

    void respondToFileDialog(const std::vector<std::string>& paths) {
        CefRefPtr<CefFileDialogCallback> cb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cb = pendingFileDialog_;
            pendingFileDialog_ = nullptr;
        }
        if (!cb) return;
        if (paths.empty()) {
            cb->Cancel();
        } else {
            std::vector<CefString> cefPaths;
            cefPaths.reserve(paths.size());
            for (const auto& p : paths) cefPaths.emplace_back(p);
            cb->Continue(cefPaths);
        }
    }

    CefRefPtr<CefBrowser> browser() const {
        std::lock_guard<std::mutex> lk(mu_);
        return browser_;
    }

    void setViewport(int w, int h, float scale) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            widthPt_ = std::max(100, w);
            heightPt_ = std::max(100, h);
            scaleFactor_ = std::max(1.0f, scale);
        }
        if (auto b = browser()) {
            b->GetHost()->NotifyScreenInfoChanged();
            b->GetHost()->WasResized();
        }
    }

    float frameStdDev() const {
        std::lock_guard<std::mutex> lk(mu_);
        return lastFrameStdDev_;
    }

    bool sampleHeadingBandContrast(float& meanLum, float& maxLum, float& minLum) const {
        std::lock_guard<std::mutex> lk(mu_);
        if (!hasHeadingBandSample_) return false;
        meanLum = headingBandMeanLum_;
        maxLum = headingBandMaxLum_;
        minLum = headingBandMinLum_;
        return true;
    }

    bool consumeFrame(lg::Image& outImage) {
        std::vector<uint8_t> local;
        int w = 0, h = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!frameDirty_ || pendingPixels_.empty()) return false;
            local.swap(pendingPixels_);
            w = pendingW_;
            h = pendingH_;
            frameDirty_ = false;
        }
        if (w <= 0 || h <= 0) return false;
        if (!outImage || outImage.width() != w || outImage.height() != h) {
            outImage = lg::Image::fromPixels(w, h, local, lg::PixelFormat::PremultipliedBGRA8);
        } else {
            outImage.update(local, lg::PixelFormat::PremultipliedBGRA8);
        }
        return static_cast<bool>(outImage);
    }

    void detachCallbacks() {
        detached_.store(true, std::memory_order_release);
        CefRefPtr<CefJSDialogCallback> jsCb;
        CefRefPtr<CefFileDialogCallback> fileCb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            callbacks_ = {};
            jsCb.swap(pendingJsDialog_);
            fileCb.swap(pendingFileDialog_);
        }
        if (jsCb) jsCb->Continue(false, "");
        if (fileCb) fileCb->Cancel();
    }

    static bool isSafeNavigableUrl(const std::string& u) {
        if (u.empty() || u.size() > 32768) return false;
        for (unsigned char ch : u) {
            if (ch < 0x20 || ch == 0x7f) return false;
        }
        return true;
    }

    void queueOrNavigate(const std::string& url) {
        if (!isSafeNavigableUrl(url)) return;
        CefRefPtr<CefBrowser> b;
        {
            std::lock_guard<std::mutex> lk(mu_);
            b = browser_;
            if (!b) pendingUrl_ = url;
        }
        if (b) {
            if (auto f = b->GetMainFrame()) f->LoadURL(url);
        }
    }

    // CefLifeSpanHandler
    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
        if (detached_.load()) {
            CefPostTask(TID_UI, new CloseCreatedBrowser(browser));
            return;
        }
        std::string pending;
        {
            std::lock_guard<std::mutex> lk(mu_);
            browser_ = browser;
            pending.swap(pendingUrl_);
        }
        bool dark = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            dark = darkMode_;
        }
        if (browser) applyColorScheme(browser, dark);
        if (browser && !pending.empty()) {
            if (auto f = browser->GetMainFrame()) f->LoadURL(pending);
        }
    }

    void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
        std::lock_guard<std::mutex> lk(mu_);
        if (browser_ && browser_->IsSame(browser)) browser_ = nullptr;
    }

    bool OnBeforePopup(CefRefPtr<CefBrowser> browser,
                       CefRefPtr<CefFrame> frame,
                       int popup_id,
                       const CefString& target_url,
                       const CefString& target_frame_name,
                       CefLifeSpanHandler::WindowOpenDisposition target_disposition,
                       bool user_gesture,
                       const CefPopupFeatures& popupFeatures,
                       CefWindowInfo& windowInfo,
                       CefRefPtr<CefClient>& client,
                       CefBrowserSettings& settings,
                       CefRefPtr<CefDictionaryValue>& extra_info,
                       bool* no_javascript_access) override {
        // Always block raw Chromium popup windows; open user-gesture http(s) links in a real new tab (or fallback in-place).
        bool allowed = user_gesture;
        if (!allowed) {
            auto& cfg = engineConfig();
            std::lock_guard lock(cfg.mu);
            auto site = cfg.settings.perSite.find(BrowserSettingsStore::normalizeHost(currentHost_));
            allowed = site != cfg.settings.perSite.end() && !site->second.popUpBlocker;
        }
        if (allowed && browser && !target_url.empty()) {
            std::string u = target_url.ToString();
            if (isSafeNavigableUrl(u) && (u.rfind("https://", 0) == 0 || u.rfind("http://", 0) == 0)) {
                if (!detached_.load(std::memory_order_acquire) && callbacks_.onOpenNewTab) {
                    callbacks_.onOpenNewTab(u);
                } else if (auto f = browser->GetMainFrame()) {
                    f->LoadURL(u);
                }
            }
        }
        return true;
    }

    // CefRenderHandler
    void GetViewRect(CefRefPtr<CefBrowser> browser, CefRect& rect) override {
        std::lock_guard<std::mutex> lk(mu_);
        rect.Set(0, 0, widthPt_, heightPt_);
    }

    bool GetScreenInfo(CefRefPtr<CefBrowser> browser, CefScreenInfo& screen_info) override {
        std::lock_guard<std::mutex> lk(mu_);
        screen_info.device_scale_factor = scaleFactor_;
        screen_info.depth = 32;
        screen_info.depth_per_component = 8;
        screen_info.is_monochrome = false;
        screen_info.rect = CefRect(0, 0, widthPt_, heightPt_);
        screen_info.available_rect = CefRect(0, 0, widthPt_, heightPt_);
        return true;
    }

    void OnPaint(CefRefPtr<CefBrowser> browser,
                 PaintElementType type,
                 const RectList& dirtyRects,
                 const void* buffer,
                 int width,
                 int height) override {
        if (type != PET_VIEW || !buffer || width <= 0 || height <= 0) return;
        size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
        {
            std::lock_guard<std::mutex> lk(mu_);
            pendingPixels_.resize(bytes);
            std::memcpy(pendingPixels_.data(), buffer, bytes);
            pendingW_ = width;
            pendingH_ = height;
            frameDirty_ = true;
            const uint8_t* px = static_cast<const uint8_t*>(buffer);
            int stepX = std::max(1, width / 48);
            int stepY = std::max(1, height / 48);
            double sum = 0.0, sumSq = 0.0;
            int cnt = 0;
            for (int y = 0; y < height; y += stepY) {
                for (int x = 0; x < width; x += stepX) {
                    size_t off = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
                    double luma = 0.114 * px[off + 0] + 0.587 * px[off + 1] + 0.299 * px[off + 2];
                    sum += luma;
                    sumSq += luma * luma;
                    ++cnt;
                }
            }
            if (cnt > 0) {
                double mean = sum / cnt;
                double var = std::max(0.0, (sumSq / cnt) - (mean * mean));
                lastFrameStdDev_ = static_cast<float>(std::sqrt(var));
            }
            int hy0 = std::max(0, static_cast<int>(height * 0.06));
            int hy1 = std::min(height, static_cast<int>(height * 0.16));
            int hx0 = std::max(0, static_cast<int>(width * 0.20));
            int hx1 = std::min(width, static_cast<int>(width * 0.80));
            double hSum = 0.0;
            float hMax = 0.0f, hMin = 255.0f;
            int hCnt = 0;
            for (int y = hy0; y < hy1; y += 2) {
                for (int x = hx0; x < hx1; x += 2) {
                    const uint8_t* px = pendingPixels_.data() + (static_cast<size_t>(y) * width + x) * 4;
                    float lum = 0.114f * px[0] + 0.587f * px[1] + 0.299f * px[2];
                    hSum += lum;
                    if (lum > hMax) hMax = lum;
                    if (lum < hMin) hMin = lum;
                    ++hCnt;
                }
            }
            if (hCnt > 0) {
                headingBandMeanLum_ = static_cast<float>(hSum / hCnt);
                headingBandMaxLum_ = hMax;
                headingBandMinLum_ = hMin;
                hasHeadingBandSample_ = true;
            }
        }
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onFrameReady) callbacks_.onFrameReady();
    }

    // CefDisplayHandler
    void OnTitleChange(CefRefPtr<CefBrowser> browser, const CefString& title) override {
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onTitleChange) callbacks_.onTitleChange(title.ToString());
    }

    void OnFaviconURLChange(CefRefPtr<CefBrowser> browser, const std::vector<CefString>& icon_urls) override {
        if (!callbacks_.onFavicon || icon_urls.empty() || currentHost_.empty()) return;
        // Prefer crisp transparent tab icons (`.svg`, standard `icon`/`favicon` PNG/ICO)
        // ahead of opaque `apple-touch-icon` / `mask-icon` blobs.
        std::vector<CefString> ranked = icon_urls;
        auto scoreIconURL = [](const CefString& cefUrl) -> int {
          std::string u = cefUrl.ToString();
          for (char& ch : u) {
            if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
          }
          int score = 50;
          if (u.find("apple-touch-icon") != std::string::npos ||
              u.find("touch-icon") != std::string::npos) {
            score -= 40;
          }
          if (u.find("mask-icon") != std::string::npos) {
            score -= 35;
          }
          if (u.find(".svg") != std::string::npos || u.find("image/svg") != std::string::npos) {
            score += 30;
          } else if (u.find(".png") != std::string::npos) {
            score += 20;
          } else if (u.find(".ico") != std::string::npos) {
            score += 12;
          }
          if (u.find("32x32") != std::string::npos || u.find("48x48") != std::string::npos ||
              u.find("64x64") != std::string::npos || u.find("32") != std::string::npos) {
            score += 10;
          }
          if (u.find("favicon") != std::string::npos) {
            score += 6;
          }
          return score;
        };
        std::stable_sort(ranked.begin(), ranked.end(),
                         [&](const CefString& a, const CefString& b) {
                           return scoreIconURL(a) > scoreIconURL(b);
                         });

        const auto generation = ++faviconGeneration_;
        CefRefPtr<SafariumCefClient> self(this);
        CefRefPtr<FaviconDownload> download = new FaviconDownload(browser, std::move(ranked),
            [self, generation](const std::vector<uint8_t>& bytes) {
                if (generation == self->faviconGeneration_ && !self->detached_ && self->callbacks_.onFavicon)
                    self->callbacks_.onFavicon(self->currentHost_, bytes);
            });
        download->next();
    }

    void OnAddressChange(CefRefPtr<CefBrowser> browser,
                         CefRefPtr<CefFrame> frame,
                         const CefString& url) override {
        if (!frame || !frame->IsMain()) return;
        std::string u = url.ToString();
        {
            std::lock_guard<std::mutex> lk(mu_);
            ++faviconGeneration_;
            currentHost_ = sx::privacy::ExtractHostFromURL(u);
        }
        {
            auto& cfg = engineConfig();
            std::lock_guard<std::mutex> lk(cfg.mu);
            if (!private_ && cfg.settings.enablePrivacyReport && cfg.privacy && !currentHost_.empty() &&
                (u.starts_with("http://") || u.starts_with("https://"))) {
                cfg.privacy->recordPageVisit(currentHost_);
            }
        }
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onAddressChange) callbacks_.onAddressChange(u);
    }

    void OnLoadingProgressChange(CefRefPtr<CefBrowser> browser, double progress) override {
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onLoadingProgress) {
            callbacks_.onLoadingProgress(static_cast<float>(std::clamp(progress, 0.0, 1.0)));
        }
    }

    bool OnConsoleMessage(CefRefPtr<CefBrowser> browser,
                          cef_log_severity_t level,
                          const CefString& message,
                          const CefString& source,
                          int line) override {
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onConsoleMessage) {
            callbacks_.onConsoleMessage(message.ToString());
        }
        return false;
    }

    void OnFullscreenModeChange(CefRefPtr<CefBrowser> browser, bool fullscreen) override {
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onFullscreenChange) callbacks_.onFullscreenChange(fullscreen);
    }

    // CefContextMenuHandler
    bool RunContextMenu(CefRefPtr<CefBrowser> browser,
                        CefRefPtr<CefFrame> frame,
                        CefRefPtr<CefContextMenuParams> params,
                        CefRefPtr<CefMenuModel> model,
                        CefRefPtr<CefRunContextMenuCallback> callback) override {
        if (callback) callback->Cancel();
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onContextMenu && params) {
            WebContextMenuParams out;
            out.x = params->GetXCoord();
            out.y = params->GetYCoord();
            out.linkUrl = params->GetLinkUrl().ToString();
            out.sourceUrl = params->GetSourceUrl().ToString();
            out.selectionText = params->GetSelectionText().ToString();
            out.isEditable = params->IsEditable();
            if (browser) {
                out.canGoBack = browser->CanGoBack();
                out.canGoForward = browser->CanGoForward();
            }
            callbacks_.onContextMenu(out);
        }
        return true;
    }

    // CefJSDialogHandler
    bool OnJSDialog(CefRefPtr<CefBrowser> browser,
                    const CefString& origin_url,
                    JSDialogType dialog_type,
                    const CefString& message_text,
                    const CefString& default_prompt_text,
                    CefRefPtr<CefJSDialogCallback> callback,
                    bool& suppress_message) override {
        suppress_message = false;
        if (detached_.load(std::memory_order_acquire) || !callbacks_.onJsDialog) {
            if (callback) callback->Continue(false, "");
            return true;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            pendingJsDialog_ = callback;
        }
        WebJsDialogRequest req;
        req.type = (dialog_type == JSDIALOGTYPE_CONFIRM)
                       ? WebJsDialogType::Confirm
                       : ((dialog_type == JSDIALOGTYPE_PROMPT) ? WebJsDialogType::Prompt : WebJsDialogType::Alert);
        req.originUrl = origin_url.ToString();
        req.message = message_text.ToString();
        req.defaultPrompt = default_prompt_text.ToString();
        callbacks_.onJsDialog(req);
        return true;
    }

    // CefDialogHandler
    bool OnFileDialog(CefRefPtr<CefBrowser> browser,
                      FileDialogMode mode,
                      const CefString& title,
                      const CefString& default_file_path,
                      const std::vector<CefString>& accept_filters,
                      const std::vector<CefString>& accept_extensions,
                      const std::vector<CefString>& accept_descriptions,
                      CefRefPtr<CefFileDialogCallback> callback) override {
        if (detached_.load(std::memory_order_acquire) || !callbacks_.onFileDialog) {
            if (callback) callback->Cancel();
            return true;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            pendingFileDialog_ = callback;
        }
        WebFileDialogRequest req;
        req.title = title.ToString();
        req.defaultFilePath = default_file_path.ToString();
        req.multiple = (mode == FILE_DIALOG_OPEN_MULTIPLE);
        callbacks_.onFileDialog(req);
        return true;
    }

    // CefLoadHandler
    void OnLoadStart(CefRefPtr<CefBrowser> browser,
                     CefRefPtr<CefFrame> frame,
                     TransitionType transition_type) override {
        if (!frame || !frame->IsMain()) return;
        bool dark = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            dark = darkMode_;
        }
        if (browser) applyColorScheme(browser, dark);
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onLoadStart) {
            callbacks_.onLoadStart(frame->GetURL().ToString());
        }
    }

    void OnLoadEnd(CefRefPtr<CefBrowser> browser,
                   CefRefPtr<CefFrame> frame,
                   int httpStatusCode) override {
        if (!frame || !frame->IsMain()) return;
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onLoadEnd) {
            callbacks_.onLoadEnd(httpStatusCode);
        }
    }

    void OnLoadingStateChange(CefRefPtr<CefBrowser> browser,
                              bool isLoading,
                              bool canGoBack,
                              bool canGoForward) override {
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onLoadingStateChange) {
            callbacks_.onLoadingStateChange(isLoading, canGoBack, canGoForward);
        }
    }

    // CefFindHandler
    void OnFindResult(CefRefPtr<CefBrowser> browser,
                      int identifier,
                      int count,
                      const CefRect& selectionRect,
                      int activeMatchOrdinal,
                      bool finalUpdate) override {
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onFindResult) {
            callbacks_.onFindResult(activeMatchOrdinal, count);
        }
    }

    // CefDownloadHandler
    bool OnBeforeDownload(CefRefPtr<CefBrowser> browser,
                          CefRefPtr<CefDownloadItem> download_item,
                          const CefString& suggested_name,
                          CefRefPtr<CefBeforeDownloadCallback> callback) override {
        std::string dir;
        {
            auto& cfg = engineConfig();
            std::lock_guard<std::mutex> lk(cfg.mu);
            dir = cfg.downloadsDir;
        }
        const bool ask = dir == "Ask for each download" || dir == "Ask";
        if (ask || dir.empty()) {
#if defined(_WIN32)
            const char* home = std::getenv("USERPROFILE");
#else
            const char* home = std::getenv("HOME");
#endif
            dir = std::string(home ? home : ".") + "/Downloads";
        }
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::string name = suggested_name.ToString();
        if (name.empty()) name = "download";
        std::string fullPath = dir + "/" + name;
        if (callback) callback->Continue(fullPath, ask);
        return true;
    }

    void OnDownloadUpdated(CefRefPtr<CefBrowser> browser,
                           CefRefPtr<CefDownloadItem> download_item,
                           CefRefPtr<CefDownloadItemCallback> callback) override {
        if (detached_.load(std::memory_order_acquire) || !download_item || !callbacks_.onDownloadUpdated) return;
        WebDownloadUpdate u;
        u.id = download_item->GetId();
        u.fullPath = download_item->GetFullPath().ToString();
        u.filename = std::filesystem::path(u.fullPath).filename().string();
        if (u.filename.empty()) u.filename = download_item->GetSuggestedFileName().ToString();
        u.url = download_item->GetURL().ToString();
        u.receivedBytes = download_item->GetReceivedBytes();
        u.totalBytes = download_item->GetTotalBytes();
        u.percentComplete = download_item->GetPercentComplete();
        u.inProgress = download_item->IsInProgress();
        u.complete = download_item->IsComplete();
        u.canceled = download_item->IsCanceled() || download_item->IsInterrupted();
        u.paused = download_item->IsPaused();
        if (callback && u.inProgress) {
            u.setPaused = [callback](bool paused) {
                if (paused) callback->Pause();
                else callback->Resume();
            };
        }
        callbacks_.onDownloadUpdated(u);
    }

    // CefRequestHandler
    CefRefPtr<CefResourceRequestHandler> GetResourceRequestHandler(
        CefRefPtr<CefBrowser> browser,
        CefRefPtr<CefFrame> frame,
        CefRefPtr<CefRequest> request,
        bool is_navigation,
        bool is_download,
        const CefString& request_initiator,
        bool& disable_default_handling) override {
        std::string host;
        {
            std::lock_guard<std::mutex> lk(mu_);
            host = currentHost_;
        }
        return new SafariumResourceRequestHandler(host, private_);
    }

private:
    mutable std::mutex mu_;
    CefRefPtr<CefBrowser> browser_;
    int widthPt_ = 1280;
    int heightPt_ = 800;
    float scaleFactor_ = 2.0f;
    uint64_t faviconGeneration_ = 0;
    std::string currentHost_;
    std::string pendingUrl_;
    bool darkMode_ = false;
    CefRefPtr<CefJSDialogCallback> pendingJsDialog_;
    CefRefPtr<CefFileDialogCallback> pendingFileDialog_;
    std::atomic<bool> detached_{false};
    const bool private_;
    WebTabCallbacks callbacks_;
    std::vector<uint8_t> pendingPixels_;
    int pendingW_ = 0;
    int pendingH_ = 0;
    bool frameDirty_ = false;
    float lastFrameStdDev_ = 0.0f;
    float headingBandMeanLum_ = 0.0f;
    float headingBandMaxLum_ = 0.0f;
    float headingBandMinLum_ = 255.0f;
    bool hasHeadingBandSample_ = false;

    IMPLEMENT_REFCOUNTING(SafariumCefClient);
};

class CefWebTab final : public WebTab {
public:
    CefWebTab(CefRefPtr<SafariumCefClient> client) : client_(std::move(client)) {}

    ~CefWebTab() override { close(); }

    void navigate(const std::string& url) override {
        client_->queueOrNavigate(url);
    }

    void goBack() override {
        if (auto b = client_->browser()) {
            if (b->CanGoBack()) b->GoBack();
        }
    }

    void goForward() override {
        if (auto b = client_->browser()) {
            if (b->CanGoForward()) b->GoForward();
        }
    }

    void reload(bool ignoreCache) override {
        if (auto b = client_->browser()) {
            if (ignoreCache) b->ReloadIgnoreCache();
            else b->Reload();
        }
    }

    void stop() override {
        if (auto b = client_->browser()) b->StopLoad();
    }

    void resize(int widthPt, int heightPt, float scaleFactor) override {
        client_->setViewport(widthPt, heightPt, scaleFactor);
        if (suppressViewportOverlay_) {
            if (auto b = client_->browser()) {
                if (auto host = b->GetHost()) {
                    CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
                    params->SetBool("show", false);
                    host->ExecuteDevToolsMethod(0, "Overlay.setShowViewportSizeOnResize", params);
                    host->ExecuteDevToolsMethod(0, "Overlay.hideHighlight", nullptr);
                    host->ExecuteDevToolsMethod(0, "Overlay.disable", nullptr);
                    host->Invalidate(PET_VIEW);
                }
            }
        }
    }

    bool consumeFrame(lg::Image& outImage) override {
        return client_->consumeFrame(outImage);
    }
    float framePixelStdDev() const override {
        return client_->frameStdDev();
    }
    bool sampleHeadingBandContrast(float& meanLum, float& maxLum, float& minLum) const override {
        return client_->sampleHeadingBandContrast(meanLum, maxLum, minLum);
    }

    void sendMouseMove(int x, int y, bool mouseLeave, uint32_t modifiers = 0) override {
        if (auto b = client_->browser()) {
            CefMouseEvent ev;
            ev.x = x;
            ev.y = y;
            ev.modifiers = modifiers;
            b->GetHost()->SendMouseMoveEvent(ev, mouseLeave);
        }
    }

    void sendMouseClick(int x, int y, int button, bool mouseUp, int clickCount) override {
        if (auto b = client_->browser()) {
            CefMouseEvent ev;
            ev.x = x;
            ev.y = y;
            ev.modifiers = 0;
            CefBrowserHost::MouseButtonType btn = MBT_LEFT;
            if (button == 1) btn = MBT_RIGHT;
            else if (button == 2) btn = MBT_MIDDLE;
            b->GetHost()->SendMouseClickEvent(ev, btn, mouseUp, std::max(1, clickCount));
        }
    }

    void sendMouseWheel(int x, int y, int deltaX, int deltaY) override {
        if (auto b = client_->browser()) {
            CefMouseEvent ev;
            ev.x = x;
            ev.y = y;
            ev.modifiers = 0;
            b->GetHost()->SendMouseWheelEvent(ev, deltaX, deltaY);
        }
    }

    void sendKeyEvent(int keyCode, uint32_t charCode, bool isDown, uint32_t modifiers, int nativeKeyCode = 0) override {
        if (auto b = client_->browser()) {
            CefKeyEvent ev;
            ev.type = isDown ? KEYEVENT_RAWKEYDOWN : KEYEVENT_KEYUP;
            ev.windows_key_code = keyCode;
            ev.native_key_code = (nativeKeyCode != 0) ? nativeKeyCode : keyCode;
            ev.character = static_cast<char16_t>(charCode);
            ev.unmodified_character = static_cast<char16_t>(charCode);
            ev.modifiers = modifiers;
            b->GetHost()->SendKeyEvent(ev);
        }
    }

    void sendCharEvent(uint32_t charCode, uint32_t modifiers) override {
        if (auto b = client_->browser()) {
            CefKeyEvent ev;
            ev.type = KEYEVENT_CHAR;
            ev.windows_key_code = static_cast<int>(charCode);
            ev.native_key_code = (charCode == 0x0Du) ? 36 : static_cast<int>(charCode);
            ev.character = static_cast<char16_t>(charCode);
            ev.unmodified_character = static_cast<char16_t>(charCode);
            ev.modifiers = modifiers;
            b->GetHost()->SendKeyEvent(ev);
        }
    }

    void setZoomFactor(float zoomFactor) override {
        if (auto b = client_->browser()) {
            float z = std::clamp(zoomFactor, 0.25f, 5.0f);
            double cefZoom = std::log(static_cast<double>(z)) / std::log(1.2);
            b->GetHost()->SetZoomLevel(cefZoom);
        }
    }

    void setColorScheme(bool dark) override {
        client_->applyColorScheme(client_->browser(), dark);
    }

    void clearDevToolsOverlay() override {
        suppressViewportOverlay_ = true;
        if (auto b = client_->browser()) {
            if (auto host = b->GetHost()) {
                CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
                params->SetBool("show", false);
                host->ExecuteDevToolsMethod(0, "Overlay.enable", nullptr);
                host->ExecuteDevToolsMethod(0, "Overlay.setShowViewportSizeOnResize", params);
                host->ExecuteDevToolsMethod(0, "Overlay.hideHighlight", nullptr);
                host->ExecuteDevToolsMethod(0, "Overlay.disable", nullptr);
                host->CloseDevTools();
                host->Invalidate(PET_VIEW);
            }
        }
    }

    void setAudioMuted(bool muted) override {
        muted_ = muted;
        if (auto b = client_->browser()) {
            b->GetHost()->SetAudioMuted(muted);
        }
    }

    bool isAudioMuted() const override {
        if (auto b = client_->browser()) {
            return b->GetHost()->IsAudioMuted();
        }
        return muted_;
    }

    void printToPdf(const std::string& path,
                    std::function<void(const std::string& path, bool ok)> onDone) override {
        if (auto b = client_->browser()) {
            if (auto h = b->GetHost()) {
                CefPdfPrintSettings settings;
                settings.print_background = true;
                h->PrintToPDF(path, settings, new SafariumPdfCallback(std::move(onDone)));
                return;
            }
        }
        if (onDone) onDone(path, false);
    }

    void respondToJsDialog(bool ok, const std::string& promptInput) override {
        client_->respondToJsDialog(ok, promptInput);
    }

    void respondToFileDialog(const std::vector<std::string>& filePaths) override {
        client_->respondToFileDialog(filePaths);
    }

    void copySelection() override {
        if (auto b = client_->browser()) { if (auto f = b->GetMainFrame()) f->Copy(); }
    }

    void pasteClipboard() override {
        if (auto b = client_->browser()) { if (auto f = b->GetMainFrame()) f->Paste(); }
    }

    std::unique_ptr<WebTab> createDevToolsTab(int widthPt, int heightPt, float scaleFactor,
                                              WebTabCallbacks callbacks,
                                              int inspectX, int inspectY) override {
        auto browser = client_->browser();
        if (!browser || !browser->GetHost()) return nullptr;
        auto host = browser->GetHost();
        CefWindowInfo window;
        window.SetAsWindowless(nullptr);
        CefBrowserSettings settings;
        settings.windowless_frame_rate = 60;
        CefPoint point(inspectX, inspectY);
        if (host->HasDevTools()) {
            host->ShowDevTools(window, nullptr, settings, point);
            return nullptr;
        }
        CefRefPtr<SafariumCefClient> devClient =
            new SafariumCefClient(widthPt, heightPt, scaleFactor, std::move(callbacks));
        host->ShowDevTools(window, devClient, settings, point);
        return std::make_unique<CefWebTab>(devClient);
    }

    void find(const std::string& text, bool forward, bool matchCase, bool findNext) override {
        if (auto b = client_->browser()) {
            if (auto h = b->GetHost()) h->Find(text, forward, matchCase, findNext);
        }
    }

    void stopFinding() override {
        if (auto b = client_->browser()) {
            if (auto h = b->GetHost()) h->StopFinding(true);
        }
    }

    void executeJavaScript(const std::string& code) override {
        if (auto b = client_->browser()) {
            if (auto f = b->GetMainFrame()) f->ExecuteJavaScript(code, f->GetURL(), 0);
        }
    }

    void startDownload(const std::string& url) override {
        if (auto b = client_->browser()) {
            if (auto h = b->GetHost()) h->StartDownload(url);
        }
    }

    void setFocus(bool focused) override {
        if (auto b = client_->browser()) {
            if (auto h = b->GetHost()) h->SetFocus(focused);
        }
    }

    void close() override {
        if (closed_) return;
        closed_ = true;
        client_->detachCallbacks();
        if (auto b = client_->browser()) {
            if (auto f = b->GetMainFrame()) {
                std::string u = f->GetURL().ToString();
                if (u.rfind("devtools://", 0) == 0) {
                    f->ExecuteJavaScript("try{window.close();}catch(e){}", u, 0);
                    f->LoadURL("about:blank");
                }
            }
            if (auto h = b->GetHost()) h->CloseBrowser(true);
            for (int i = 0; i < 8; ++i) CefDoMessageLoopWork();
        }
    }

private:
    CefRefPtr<SafariumCefClient> client_;
    bool closed_ = false;
    bool muted_ = false;
    bool suppressViewportOverlay_ = false;
};

} // namespace

int WebEngine::executeSubprocess(int argc, char** argv, void* sandbox) {
#if defined(_WIN32)
    CefMainArgs mainArgs(GetModuleHandle(nullptr));
    return CefExecuteProcess(mainArgs, nullptr, sandbox);
#elif !defined(__APPLE__)
    CefMainArgs mainArgs(argc, argv);
    return CefExecuteProcess(mainArgs, nullptr, sandbox);
#else
    (void)argc; (void)argv;
    return -1;
#endif
}

WebEngine& WebEngine::shared() {
    static WebEngine inst;
    return inst;
}

bool WebEngine::initialize(int argc, char** argv, void* sandbox,
                           PrivacyEngine* privacyEngine,
                           const std::string& downloadsDir) {
    if (initialized_) return true;
    privacyEngine_ = privacyEngine;
    downloadsDir_ = downloadsDir;
    {
        auto& cfg = engineConfig();
        std::lock_guard<std::mutex> lk(cfg.mu);
        cfg.privacy = privacyEngine;
        cfg.downloadsDir = downloadsDir;
    }


#ifdef _WIN32
    (void)argc; (void)argv;
    CefMainArgs mainArgs(GetModuleHandle(nullptr));
#else
    CefMainArgs mainArgs(argc, argv);
#endif
    CefSettings settings;
    settings.windowless_rendering_enabled = true;
    settings.external_message_pump = true;
    settings.no_sandbox = sandbox == nullptr;
    settings.log_severity = LOGSEVERITY_WARNING;

#if defined(__APPLE__)
    const std::string bundleDir = SAFARIUM_BUNDLE_DIR;
    const std::string frameworkDir =
        bundleDir + "/Contents/Frameworks/Chromium Embedded Framework.framework";
    const std::string frameworkBin = frameworkDir + "/Chromium Embedded Framework";
    const std::string helperBin =
        bundleDir + "/Contents/Frameworks/Safarium Helper.app/Contents/MacOS/Safarium Helper";

    if (!std::filesystem::exists(frameworkBin) || !std::filesystem::exists(helperBin)) {
        std::fprintf(stderr, "[SafariumCPP] CEF framework/helper not found at %s.\n",
                     bundleDir.c_str());
        return false;
    }
    if (!cef_load_library(frameworkBin.c_str())) {
        std::fprintf(stderr, "[SafariumCPP] cef_load_library failed for %s\n", frameworkBin.c_str());
        return false;
    }
    libraryLoaded_ = true;
    CefString(&settings.main_bundle_path).FromString(bundleDir);
    CefString(&settings.framework_dir_path).FromString(frameworkDir);
    CefString(&settings.browser_subprocess_path).FromString(helperBin);
#endif

    std::string profileDir = BrowserSettingsStore::appSupportDir() + "/ProfileCPP";
    std::error_code ec;
    std::filesystem::create_directories(profileDir, ec);

    CefString(&settings.root_cache_path).FromString(profileDir);
    CefString(&settings.cache_path).FromString(profileDir);

    CefRefPtr<SafariumCefApp> app = new SafariumCefApp();
    if (!CefInitialize(mainArgs, settings, app, sandbox)) {
        std::fprintf(stderr, "[SafariumCPP] CefInitialize failed.\n");
        return false;
    }

    initialized_ = true;
    applySettings(engineConfig().settings);
    return true;
}

void WebEngine::shutdown() {
    if (!initialized_) return;
    engineConfig().privateContext = nullptr;
    CefShutdown();
    initialized_ = false;
#if defined(__APPLE__)
    if (libraryLoaded_) {
        cef_unload_library();
        libraryLoaded_ = false;
    }
#endif
}

void WebEngine::pumpMessageLoop() {
    if (!initialized_) return;
    CefDoMessageLoopWork();
}

static void SXDisableChromiumAutofillInContext(CefRefPtr<CefRequestContext> ctx) {
  if (!ctx) return;
  auto setFalse = [&](const char *name) {
    CefRefPtr<CefValue> v = CefValue::Create();
    v->SetBool(false);
    CefString err;
    ctx->SetPreference(name, v, err);
  };
  // Disable all built-in Chromium password, address, payment, AI, and autocomplete autofill
  // so no browser autofill popups appear and third-party password managers (e.g. Bitwarden) are unaffected.
  setFalse("credentials_enable_service");
  setFalse("credentials_enable_autosignin");
  setFalse("profile.password_manager_enabled");
  setFalse("profile.password_manager_leak_detection");
  setFalse("autofill.enabled");
  setFalse("autofill.profile_enabled");
  setFalse("autofill.credit_card_enabled");
  setFalse("autofill.credit_card_fido_auth_enabled");
  setFalse("autofill.bnpl_enabled");
  setFalse("autofill.email_verification_enabled");
  setFalse("autofill.wallet_import_enabled");
  setFalse("autofill.payment_card_benefits");
  setFalse("autofill.payment_cvc_storage");
  setFalse("autofill.autofill_ai.identity_entities_enabled");
  setFalse("autofill.autofill_ai.shopping_entities_enabled");
  setFalse("autofill.autofill_ai.travel_entities_enabled");
  setFalse("autofill.gmail_otp_filling.enabled");
  setFalse("autofill.at_memory.double_ctrl_trigger_enabled");
  setFalse("payments.can_make_payment_enabled");
}

static void applyPreferences(CefRefPtr<CefRequestContext> context, const BrowserSettingsData& s) {
    if (!context) return;
    SXDisableChromiumAutofillInContext(context);
    auto set = [&](const char* name, auto value) {
        auto pref = CefValue::Create();
        if constexpr (std::is_same_v<decltype(value), bool>) pref->SetBool(value);
        else if constexpr (std::is_same_v<decltype(value), int>) pref->SetInt(value);
        else pref->SetString(value);
        CefString error;
        context->SetPreference(name, pref, error);
    };
    set("privacy_sandbox.m1.topics_enabled", false);
    set("privacy_sandbox.m1.fledge_enabled", false);
    set("privacy_sandbox.m1.ad_measurement_enabled", false);
    set("safebrowsing.enabled", s.fraudulentWebsiteWarning);
    set("enable_do_not_track", s.preventCrossSiteTracking);
    set("webkit.webprefs.javascript_enabled", s.enableJavaScript);
    set("profile.default_content_setting_values.javascript", s.enableJavaScript ? 1 : 2);
    set("profile.default_content_setting_values.cookies", s.blockAllCookies ? 2 : 1);
    set("profile.cookie_controls_mode", s.preventCrossSiteTracking ? 1 : 0);
    set("webrtc.ip_handling_policy", s.hideIPAddressFromTrackers ? "default_public_interface_only" : "default");
}

void WebEngine::applySettings(const BrowserSettingsData& settings) {
    auto& cfg = engineConfig();
    {
        std::lock_guard lock(cfg.mu);
        cfg.settings = settings;
    }
    if (!initialized_) return;
    applyPreferences(CefRequestContext::GetGlobalContext(), settings);
    applyPreferences(cfg.privateContext, settings);
}

void WebEngine::setDownloadsDirectory(const std::string& dir) {
    auto& cfg = engineConfig();
    std::lock_guard<std::mutex> lk(cfg.mu);
    cfg.downloadsDir = dir;
}

std::unique_ptr<WebTab> WebEngine::createTab(const std::string& initialUrl,
                                             int widthPt, int heightPt, float scaleFactor,
                                             WebTabCallbacks callbacks) {
    if (!initialized_) return nullptr;

    CefRefPtr<CefRequestContext> context;
    if (callbacks.privateMode) {
        auto& cfg = engineConfig();
        if (!cfg.privateContext) {
            CefRequestContextSettings options;
            cfg.privateContext = CefRequestContext::CreateContext(options, nullptr);
            if (!cfg.privateContext) return nullptr;
            applyPreferences(cfg.privateContext, cfg.settings);
        }
        context = cfg.privateContext;
    }
    CefRefPtr<SafariumCefClient> client =
        new SafariumCefClient(widthPt, heightPt, scaleFactor, std::move(callbacks));

    CefWindowInfo windowInfo;
    windowInfo.SetAsWindowless(nullptr);

    CefBrowserSettings browserSettings;
    browserSettings.windowless_frame_rate = 60;
    browserSettings.background_color = CefColorSetARGB(255, 255, 255, 255);

    if (!CefBrowserHost::CreateBrowser(windowInfo, client, initialUrl, browserSettings, nullptr, context)) return nullptr;
    return std::make_unique<CefWebTab>(std::move(client));
}

} // namespace safarium
