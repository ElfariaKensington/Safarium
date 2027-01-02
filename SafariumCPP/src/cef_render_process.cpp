#include "cef_render_process.hpp"
#include "pip_page_script.hpp"
#include "web_elements_scripts.hpp"
#include "include/cef_browser.h"
#include "include/cef_dom.h"
#include "include/cef_frame.h"
#include "include/cef_process_message.h"
#include "include/cef_render_process_handler.h"
#include "include/cef_shared_process_message_builder.h"
#include "include/cef_v8.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace safarium {
namespace {

uint64_t nextRandomU64() {
    static thread_local std::mt19937_64 rng{[]() {
        std::random_device rd;
        const auto now = static_cast<uint64_t>(
            std::chrono::high_resolution_clock::now().time_since_epoch().count());
        std::seed_seq seq{rd(), rd(), rd(), rd(),
                          static_cast<unsigned int>(now & 0xFFFFFFFFu),
                          static_cast<unsigned int>(now >> 32)};
        return std::mt19937_64(seq);
    }()};
    return rng();
}

std::string defaultSessionSalt() {
    static const std::string salt = []() {
        const uint64_t a = nextRandomU64();
        const uint64_t b = nextRandomU64();
        char hex[33];
        std::snprintf(hex, sizeof(hex), "%016llx%016llx",
                      static_cast<unsigned long long>(a),
                      static_cast<unsigned long long>(b));
        return std::string(hex);
    }();
    return salt;
}

std::string generateNavNonce() {
    const uint64_t val = nextRandomU64();
    char hex[17];
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(val));
    return std::string(hex);
}

std::string normalizeHost(std::string host) {
    std::transform(host.begin(), host.end(), host.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    while (!host.empty() && host.back() == '.') host.pop_back();
    if (host.rfind("www.", 0) == 0 && host.size() > 4) host.erase(0, 4);
    return host;
}

std::string registrableDomain(std::string host) {
    host = normalizeHost(std::move(host));
    if (host.empty()) return "";
    if (host.front() == '[' && host.back() == ']' && host.size() > 2)
        return host.substr(1, host.size() - 2);
    if (host.find(':') != std::string::npos) return host;
    bool allDigitsOrDots = true;
    for (char c : host) {
        if (!std::isdigit(static_cast<unsigned char>(c)) && c != '.') {
            allDigitsOrDots = false;
            break;
        }
    }
    if (allDigitsOrDots) return host;

    std::vector<std::string> labels;
    size_t start = 0;
    while (start <= host.size()) {
        size_t dot = host.find('.', start);
        if (dot == std::string::npos) {
            if (start < host.size()) labels.push_back(host.substr(start));
            break;
        }
        if (dot > start) labels.push_back(host.substr(start, dot - start));
        start = dot + 1;
    }
    if (labels.size() <= 2) return host;
    static const std::unordered_set<std::string> kMultiPartTlds = {
        "co.uk", "org.uk", "ac.uk", "gov.uk", "net.uk",
        "com.au", "net.au", "org.au", "edu.au", "gov.au",
        "co.jp", "ne.jp", "or.jp", "ac.jp", "go.jp",
        "com.br", "net.br", "org.br", "gov.br",
        "com.cn", "net.cn", "org.cn", "gov.cn",
        "co.in", "net.in", "org.in", "ac.in", "gov.in",
        "co.kr", "or.kr", "ne.kr", "go.kr",
        "co.nz", "net.nz", "org.nz", "govt.nz",
        "co.za", "org.za", "gov.za", "com.mx", "com.sg", "com.hk", "com.tw",
        "com.ar", "com.co", "com.pl", "com.ua", "com.my", "com.ph", "co.id", "co.il", "co.th"
    };
    std::string lastTwo = labels[labels.size() - 2] + "." + labels.back();
    if (kMultiPartTlds.count(lastTwo) > 0 && labels.size() >= 3)
        return labels[labels.size() - 3] + "." + lastTwo;
    return lastTwo;
}

void parseCommaHosts(const std::string& csv, std::unordered_set<std::string>& out) {
    out.clear();
    size_t start = 0;
    while (start < csv.size()) {
        size_t comma = csv.find(',', start);
        std::string item = (comma == std::string::npos) ? csv.substr(start) : csv.substr(start, comma - start);
        std::string norm = normalizeHost(std::move(item));
        if (!norm.empty()) out.insert(std::move(norm));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
}

std::string extractHostFromURL(const std::string& urlStr) {
    if (urlStr.empty()) return "";
    size_t schemePos = urlStr.find("://");
    if (schemePos == std::string::npos) return "";
    size_t hostStart = schemePos + 3;
    size_t pathStart = urlStr.find_first_of("/?#", hostStart);
    size_t authEnd = (pathStart == std::string::npos) ? urlStr.size() : pathStart;
    size_t atPos = urlStr.rfind('@', authEnd > 0 ? authEnd - 1 : 0);
    if (atPos != std::string::npos && atPos >= hostStart && atPos < authEnd)
        hostStart = atPos + 1;
    if (hostStart >= authEnd) return "";
    size_t hostEnd = authEnd;
    if (urlStr[hostStart] == '[') {
        size_t closeBracket = urlStr.find(']', hostStart);
        if (closeBracket != std::string::npos && closeBracket < authEnd)
            hostEnd = closeBracket + 1;
    } else {
        size_t colonPos = urlStr.find(':', hostStart);
        if (colonPos != std::string::npos && colonPos < authEnd)
            hostEnd = colonPos;
    }
    if (hostEnd <= hostStart) return "";
    return normalizeHost(urlStr.substr(hostStart, hostEnd - hostStart));
}

bool startsWithCaseInsensitive(const std::string& str, const char* prefix) {
    if (!prefix) return false;
    size_t len = std::strlen(prefix);
    if (str.size() < len) return false;
    for (size_t i = 0; i < len; ++i) {
        if (std::tolower(static_cast<unsigned char>(str[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool isHttpScheme(const std::string& url) {
    return startsWithCaseInsensitive(url, "http://") ||
           startsWithCaseInsensitive(url, "https://");
}

bool isInternalScheme(const std::string& url) {
    return startsWithCaseInsensitive(url, "chrome://") ||
           startsWithCaseInsensitive(url, "chrome-extension://") ||
           startsWithCaseInsensitive(url, "devtools://") ||
           startsWithCaseInsensitive(url, "safarium:") ||
           startsWithCaseInsensitive(url, "view-source:");
}

struct RenderPrivacyConfig {
    int refCount = 0;
    bool isPrivate = false;
    bool fpEnabled = true;
    int fpScope = 1;    // 0 = Private Only, 1 = All Browsing
    bool gpcEnabled = false;
    int level = 0;      // 0 = Standard, 1 = Strict
    int cbDefault = 0;  // 0 = On, 1 = Off
    int micDefault = 0; // 0 = Ask, 1 = Deny, 2 = Allow
    int camDefault = 0; // 0 = Ask, 1 = Deny, 2 = Allow
    std::string sessionSalt;
    std::unordered_set<std::string> disabledHosts;
    std::unordered_set<std::string> enabledHosts;
    std::unordered_set<std::string> micAllowedHosts;
    std::unordered_set<std::string> camAllowedHosts;
};

RenderPrivacyConfig& launchPrivacyConfig() {
    static RenderPrivacyConfig* cfg = new RenderPrivacyConfig();
    return *cfg;
}

struct PrivacyRealmCache {
    CefRefPtr<CefV8Context> mainContext;
    CefRefPtr<CefV8Value> installIntoRealmFn;
    std::string key;
};

#if defined(_WIN32)
constexpr const char* kMaskedWebGLVendor = "Google Inc. (Microsoft)";
constexpr const char* kMaskedWebGLRenderer = "ANGLE (Microsoft, D3D11 Renderer, Direct3D11)";
#elif defined(__APPLE__)
constexpr const char* kMaskedWebGLVendor = "Google Inc. (Apple)";
constexpr const char* kMaskedWebGLRenderer = "ANGLE (Apple, ANGLE Metal Renderer: Apple GPU, Unspecified Version)";
#else
constexpr const char* kMaskedWebGLVendor = "Google Inc. (Mesa)";
constexpr const char* kMaskedWebGLRenderer = "ANGLE (Mesa, Vulkan Renderer, OpenGL)";
#endif

// Cross-platform CEF renderer-process hooks for Windows & Linux so web pages get
// byte-for-byte identical native Safari form controls, Liquid Glass <video controls>
// Shadow DOM HUD, fullscreen hooks, tab audio detection, and anti-fingerprinting /
// GPC privacy protections as macOS (SXHelperMain.mm).
class SafariumRenderV8Handler final : public CefV8Handler {
public:
    explicit SafariumRenderV8Handler(CefRefPtr<CefFrame> frame) : frame_(std::move(frame)) {}

    bool Execute(const CefString& name,
                 CefRefPtr<CefV8Value>,
                 const CefV8ValueList& arguments,
                 CefRefPtr<CefV8Value>&,
                 CefString&) override {
        if (!frame_ || !frame_->IsValid()) return false;
        if (name == "spaceScroll" && arguments.size() == 5) {
            auto msg = CefProcessMessage::Create("sx.space_scroll");
            auto args = msg->GetArgumentList();
            args->SetInt(0, arguments[0]->GetIntValue());
            args->SetBool(1, arguments[1]->GetBoolValue());
            args->SetDouble(2, arguments[2]->GetDoubleValue());
            args->SetDouble(3, arguments[3]->GetDoubleValue());
            args->SetBool(4, arguments[4]->GetBoolValue());
            frame_->SendProcessMessage(PID_BROWSER, msg);
            return true;
        }
        if (name == "reportMetrics" && arguments.size() >= 11) {
            auto msg = CefProcessMessage::Create("sx.telemetry");
            auto args = msg->GetArgumentList();
            const int argCount = arguments.size() >= 16 ? 16
                : (arguments.size() >= 15 ? 15
                : (arguments.size() >= 13 ? 13 : (arguments.size() >= 12 ? 12 : 11)));
            args->SetSize(argCount);
            for (int i : {0, 1, 2, 4, 10}) args->SetDouble(i, arguments[i]->GetDoubleValue());
            for (int i : {3, 5, 6, 7, 8, 9}) args->SetBool(i, arguments[i]->GetBoolValue());
            if (argCount >= 12) args->SetBool(11, arguments[11]->GetBoolValue());
            if (argCount >= 13) args->SetBool(12, arguments[12]->GetBoolValue());
            if (argCount >= 15) {
                args->SetDouble(13, arguments[13]->GetDoubleValue());
                args->SetDouble(14, arguments[14]->GetDoubleValue());
            }
            if (argCount >= 16) args->SetDouble(15, arguments[15]->GetDoubleValue());
            frame_->SendProcessMessage(PID_BROWSER, msg);
            return true;
        }
        if (name == "reportAudible" && arguments.size() >= 1) {
            auto msg = CefProcessMessage::Create("sx.audible");
            msg->GetArgumentList()->SetBool(0, arguments[0]->GetBoolValue());
            frame_->SendProcessMessage(PID_BROWSER, msg);
            return true;
        }
        if (name == "reportNativeVideo" && arguments.size() >= 8) {
            auto msg = CefProcessMessage::Create("sx.native_video");
            auto args = msg->GetArgumentList();
            args->SetString(0, arguments[0]->GetStringValue());
            args->SetString(1, arguments[1]->GetStringValue());
            args->SetDouble(2, arguments[2]->GetDoubleValue());
            args->SetDouble(3, arguments[3]->GetDoubleValue());
            args->SetDouble(4, arguments[4]->GetDoubleValue());
            args->SetDouble(5, arguments[5]->GetDoubleValue());
            args->SetBool(6, arguments[6]->GetBoolValue());
            args->SetBool(7, arguments[7]->GetBoolValue());
            frame_->SendProcessMessage(PID_BROWSER, msg);
            return true;
        }
        if (name == "reportPipEvent" && arguments.size() >= 2) {
            auto msg = CefProcessMessage::Create("sx.pip_event");
            auto args = msg->GetArgumentList();
            args->SetString(0, arguments[0]->GetStringValue());
            args->SetString(1, arguments[1]->GetStringValue());
            args->SetString(2, frame_->GetIdentifier());
            frame_->SendProcessMessage(PID_BROWSER, msg);
            return true;
        }
        if (name == "pushPipFrame" && arguments.size() >= 4 && arguments[0]->IsArrayBuffer()) {
            const int w = arguments[1]->GetIntValue();
            const int h = arguments[2]->GetIntValue();
            const uint64_t seq = static_cast<uint64_t>(std::max(0.0, arguments[3]->GetDoubleValue()));
            const size_t byteLen = arguments[0]->GetArrayBufferByteLength();
            const void* src = arguments[0]->GetArrayBufferData();
            if (src && w > 0 && h > 0 && w <= 1920 && h <= 1080) {
                const size_t expected = size_t(w) * size_t(h) * 4u;
                if (byteLen >= expected) {
                    const size_t total = sizeof(PipFramePacketHeader) + expected;
                    auto builder = CefSharedProcessMessageBuilder::Create("sx.pip_frame", total);
                    if (builder && builder->IsValid()) {
                        uint8_t* dst = static_cast<uint8_t*>(builder->Memory());
                        PipFramePacketHeader hdr{};
                        hdr.magic = kPipFrameMagic;
                        hdr.width = static_cast<uint32_t>(w);
                        hdr.height = static_cast<uint32_t>(h);
                        hdr.flags = 0u;
                        hdr.seq = seq;
                        std::memcpy(dst, &hdr, sizeof(hdr));
                        std::memcpy(dst + sizeof(hdr), src, expected);
                        frame_->SendProcessMessage(PID_BROWSER, builder->Build());
                    }
                }
            }
            return true;
        }
        if (name == "reportPrivacyFpEvent" && arguments.size() >= 1) {
            auto msg = CefProcessMessage::Create("sx_privacy_fp_event");
            msg->GetArgumentList()->SetString(0, arguments[0]->GetStringValue());
            frame_->SendProcessMessage(PID_BROWSER, msg);
            return true;
        }
        return false;
    }

private:
    CefRefPtr<CefFrame> frame_;
    IMPLEMENT_REFCOUNTING(SafariumRenderV8Handler);
};

class SafariumRenderApp final : public CefApp, public CefRenderProcessHandler {
public:
    void OnBeforeCommandLineProcessing(const CefString&,
                                       CefRefPtr<CefCommandLine> command_line) override {
        initRenderPrivacyFromCommandLine(command_line);
    }

    CefRefPtr<CefRenderProcessHandler> GetRenderProcessHandler() override { return this; }

    void OnBrowserCreated(CefRefPtr<CefBrowser> browser,
                          CefRefPtr<CefDictionaryValue> extra_info) override {
        if (!browser) return;
        const int bid = browser->GetIdentifier();
        bool deferMedia = false;
        if (extra_info && extra_info->HasKey("sx_defer_media")) {
            deferMedia = extra_info->GetBool("sx_defer_media");
        }
        deferMediaByBrowser_[bid] = deferMedia;

        bool offscreenShell = false;
        if (extra_info && extra_info->HasKey("sx_offscreen_shell")) {
            offscreenShell = extra_info->GetBool("sx_offscreen_shell");
        }
        offscreenShellByBrowser_[bid] = offscreenShell;

        if (extra_info && extra_info->HasKey("sx_is_ext_popup") && extra_info->GetBool("sx_is_ext_popup")) {
            extensionPopupBrowsers_.insert(bid);
        }

        auto existingIt = privacyConfigs_.find(bid);
        if (existingIt == privacyConfigs_.end()) {
            RenderPrivacyConfig initial = launchPrivacyConfig();
            initial.refCount = 0;
            existingIt = privacyConfigs_.emplace(bid, std::move(initial)).first;
        }
        RenderPrivacyConfig& pcfg = existingIt->second;
        pcfg.refCount += 1;
        if (extra_info) {
            if (extra_info->HasKey("sx_privacy_is_private") && extra_info->GetType("sx_privacy_is_private") == VTYPE_BOOL)
                pcfg.isPrivate = extra_info->GetBool("sx_privacy_is_private");
            if (extra_info->HasKey("sx_privacy_fp_enabled") && extra_info->GetType("sx_privacy_fp_enabled") == VTYPE_BOOL)
                pcfg.fpEnabled = extra_info->GetBool("sx_privacy_fp_enabled");
            if (extra_info->HasKey("sx_privacy_fp_scope") && extra_info->GetType("sx_privacy_fp_scope") == VTYPE_INT)
                pcfg.fpScope = extra_info->GetInt("sx_privacy_fp_scope");
            if (extra_info->HasKey("sx_privacy_gpc_enabled") && extra_info->GetType("sx_privacy_gpc_enabled") == VTYPE_BOOL)
                pcfg.gpcEnabled = extra_info->GetBool("sx_privacy_gpc_enabled");
            if (extra_info->HasKey("sx_privacy_level") && extra_info->GetType("sx_privacy_level") == VTYPE_INT)
                pcfg.level = extra_info->GetInt("sx_privacy_level");
            if (extra_info->HasKey("sx_privacy_cb_default") && extra_info->GetType("sx_privacy_cb_default") == VTYPE_INT)
                pcfg.cbDefault = extra_info->GetInt("sx_privacy_cb_default");
            if (extra_info->HasKey("sx_privacy_mic_default") && extra_info->GetType("sx_privacy_mic_default") == VTYPE_INT)
                pcfg.micDefault = extra_info->GetInt("sx_privacy_mic_default");
            if (extra_info->HasKey("sx_privacy_cam_default") && extra_info->GetType("sx_privacy_cam_default") == VTYPE_INT)
                pcfg.camDefault = extra_info->GetInt("sx_privacy_cam_default");
            if (extra_info->HasKey("sx_privacy_session_salt") && extra_info->GetType("sx_privacy_session_salt") == VTYPE_STRING)
                pcfg.sessionSalt = extra_info->GetString("sx_privacy_session_salt").ToString();

            auto loadHostList = [&](const char* key, std::unordered_set<std::string>& dest) {
                if (extra_info->HasKey(key) && extra_info->GetType(key) == VTYPE_LIST) {
                    dest.clear();
                    if (auto list = extra_info->GetList(key)) {
                        const size_t count = list->GetSize();
                        for (size_t i = 0; i < count; ++i) {
                            if (list->GetType(i) == VTYPE_STRING) {
                                std::string h = normalizeHost(list->GetString(i).ToString());
                                if (!h.empty()) dest.insert(std::move(h));
                            }
                        }
                    }
                }
            };
            loadHostList("sx_privacy_disabled_hosts", pcfg.disabledHosts);
            loadHostList("sx_privacy_enabled_hosts", pcfg.enabledHosts);
            loadHostList("sx_privacy_mic_allowed_hosts", pcfg.micAllowedHosts);
            loadHostList("sx_privacy_cam_allowed_hosts", pcfg.camAllowedHosts);
        }
        if (pcfg.sessionSalt.empty()) pcfg.sessionSalt = defaultSessionSalt();

        if (auto mainFrame = browser->GetMainFrame(); mainFrame && mainFrame->IsValid()) {
            mainFrame->SendProcessMessage(PID_BROWSER, CefProcessMessage::Create("sx_privacy_request_config"));
        }
    }

    void OnBrowserDestroyed(CefRefPtr<CefBrowser> browser) override {
        if (!browser) return;
        const int bid = browser->GetIdentifier();
        deferMediaByBrowser_.erase(bid);
        offscreenShellByBrowser_.erase(bid);
        extensionPopupBrowsers_.erase(bid);
        auto pit = privacyConfigs_.find(bid);
        if (pit != privacyConfigs_.end()) {
            pit->second.refCount -= 1;
            if (pit->second.refCount <= 0) {
                privacyConfigs_.erase(pit);
                mainFrameNavNonces_.erase(bid);
                privacyRealmCaches_.erase(bid);
            }
        }
    }

    bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser,
                                  CefRefPtr<CefFrame> frame,
                                  CefProcessId,
                                  CefRefPtr<CefProcessMessage> message) override {
        if (!browser || !message) return false;
        const auto name = message->GetName();
        if (name == "sx_privacy_config_update") {
            auto args = message->GetArgumentList();
            if (args && args->GetSize() >= 1 && args->GetType(0) == VTYPE_DICTIONARY) {
                if (auto dict = args->GetDictionary(0)) {
                    const int bid = browser->GetIdentifier();
                    auto pit = privacyConfigs_.find(bid);
                    if (pit == privacyConfigs_.end()) {
                        RenderPrivacyConfig initial = launchPrivacyConfig();
                        initial.refCount = 1;
                        pit = privacyConfigs_.emplace(bid, std::move(initial)).first;
                    }
                    RenderPrivacyConfig& pcfg = pit->second;
                    if (dict->HasKey("is_private") && dict->GetType("is_private") == VTYPE_BOOL)
                        pcfg.isPrivate = dict->GetBool("is_private");
                    if (dict->HasKey("session_salt") && dict->GetType("session_salt") == VTYPE_STRING) {
                        std::string s = dict->GetString("session_salt").ToString();
                        if (!s.empty()) pcfg.sessionSalt = std::move(s);
                    }
                    if (pcfg.sessionSalt.empty()) pcfg.sessionSalt = defaultSessionSalt();
                    if (dict->HasKey("fp_enabled") && dict->GetType("fp_enabled") == VTYPE_BOOL)
                        pcfg.fpEnabled = dict->GetBool("fp_enabled");
                    if (dict->HasKey("fp_scope") && dict->GetType("fp_scope") == VTYPE_INT)
                        pcfg.fpScope = dict->GetInt("fp_scope");
                    if (dict->HasKey("gpc_enabled") && dict->GetType("gpc_enabled") == VTYPE_BOOL)
                        pcfg.gpcEnabled = dict->GetBool("gpc_enabled");
                    if (dict->HasKey("level") && dict->GetType("level") == VTYPE_INT)
                        pcfg.level = dict->GetInt("level");
                    if (dict->HasKey("cb_default") && dict->GetType("cb_default") == VTYPE_INT)
                        pcfg.cbDefault = dict->GetInt("cb_default");
                    if (dict->HasKey("mic_default") && dict->GetType("mic_default") == VTYPE_INT)
                        pcfg.micDefault = dict->GetInt("mic_default");
                    if (dict->HasKey("cam_default") && dict->GetType("cam_default") == VTYPE_INT)
                        pcfg.camDefault = dict->GetInt("cam_default");

                    auto loadHostList = [&](const char* key, std::unordered_set<std::string>& dest) {
                        if (dict->HasKey(key) && dict->GetType(key) == VTYPE_LIST) {
                            dest.clear();
                            if (auto list = dict->GetList(key)) {
                                const size_t count = list->GetSize();
                                for (size_t i = 0; i < count; ++i) {
                                    if (list->GetType(i) == VTYPE_STRING) {
                                        std::string h = normalizeHost(list->GetString(i).ToString());
                                        if (!h.empty()) dest.insert(std::move(h));
                                    }
                                }
                            }
                        }
                    };
                    loadHostList("disabled_hosts", pcfg.disabledHosts);
                    loadHostList("enabled_hosts", pcfg.enabledHosts);
                    loadHostList("mic_allowed_hosts", pcfg.micAllowedHosts);
                    loadHostList("cam_allowed_hosts", pcfg.camAllowedHosts);
                }
            }
            return true;
        }
        if (name == "sx.probe_point" || name == "sx.scroll_to") {
            auto it = frame ? scrollHooks_.find(frame->GetIdentifier().ToString()) : scrollHooks_.end();
            if (it == scrollHooks_.end() || !it->second.context->Enter()) return true;
            auto args = message->GetArgumentList();
            if (name == "sx.probe_point" && args->GetSize() >= 2) {
                it->second.probe->ExecuteFunction(nullptr, {CefV8Value::CreateInt(args->GetInt(0)), CefV8Value::CreateInt(args->GetInt(1))});
            } else if (name == "sx.scroll_to" && args->GetSize() >= 1) {
                it->second.scrollTo->ExecuteFunction(nullptr, {CefV8Value::CreateDouble(args->GetDouble(0))});
            }
            it->second.context->Exit();
            return true;
        }
        if (message->GetName() == "sx.bg_media_gate") {
            auto args = message->GetArgumentList();
            bool deferMedia = args && args->GetSize() >= 1 ? args->GetBool(0) : false;
            deferMediaByBrowser_[browser->GetIdentifier()] = deferMedia;
            const std::string code = std::string("if(typeof window.__sxSetDeferMedia==='function')window.__sxSetDeferMedia(") +
                                     (deferMedia ? "true" : "false") + ");";
            if (frame && frame->IsValid()) {
                frame->ExecuteJavaScript(code, frame->GetURL(), 0);
            } else {
                std::vector<CefString> ids;
                browser->GetFrameIdentifiers(ids);
                for (const auto& fid : ids) {
                    if (auto f = browser->GetFrameByIdentifier(fid); f && f->IsValid()) {
                        f->ExecuteJavaScript(code, f->GetURL(), 0);
                    }
                }
            }
            return true;
        }
        return false;
    }

    void OnFocusedNodeChanged(CefRefPtr<CefBrowser> browser,
                              CefRefPtr<CefFrame> frame,
                              CefRefPtr<CefDOMNode> node) override {
        if (!browser) return;
        auto targetFrame = (frame && frame->IsValid()) ? frame : browser->GetMainFrame();
        if (!targetFrame || !targetFrame->IsValid()) return;
        bool editable = false;
        if (node) {
            if (node->IsEditable()) {
                editable = true;
            } else if (node->IsElement()) {
                std::string tag = node->GetElementTagName().ToString();
                std::transform(tag.begin(), tag.end(), tag.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (tag == "textarea") {
                    editable = true;
                } else if (tag == "input") {
                    std::string type = node->GetElementAttribute("type").ToString();
                    std::transform(type.begin(), type.end(), type.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    editable = type.empty() || type == "text" || type == "search" || type == "url" ||
                               type == "tel" || type == "email" || type == "password" || type == "number";
                }
            }
        }
        auto msg = CefProcessMessage::Create("sx.editable_focus");
        msg->GetArgumentList()->SetBool(0, editable);
        targetFrame->SendProcessMessage(PID_BROWSER, msg);
    }

    void OnContextReleased(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                           CefRefPtr<CefV8Context> context) override {
        if (!frame || !context) return;
        const auto it = scrollHooks_.find(frame->GetIdentifier().ToString());
        if (it != scrollHooks_.end() && it->second.context->IsSame(context)) scrollHooks_.erase(it);
        if (browser) {
            auto cit = privacyRealmCaches_.find(browser->GetIdentifier());
            if (cit != privacyRealmCaches_.end() && cit->second.mainContext && cit->second.mainContext->IsSame(context)) {
                privacyRealmCaches_.erase(cit);
            }
        }
    }

    void OnContextCreated(CefRefPtr<CefBrowser> browser,
                          CefRefPtr<CefFrame> frame,
                          CefRefPtr<CefV8Context> context) override {
        if (!browser || !frame || !context) return;
        const std::string url = frame->GetURL().ToString();
        if (url.starts_with("chrome-extension://") || url.starts_with("devtools://") ||
            url.starts_with("chrome://")) return;
        CefRefPtr<CefV8Context> mainCtx = frame->GetV8Context();
        const bool isMainWorld = mainCtx && mainCtx->IsSame(context);
        if (!isMainWorld) {
            if (extensionPopupBrowsers_.find(browser->GetIdentifier()) == extensionPopupBrowsers_.end() &&
                context->Enter()) {
                CefRefPtr<CefV8Value> result;
                CefRefPtr<CefV8Exception> ex;
                context->Eval(pipIsolatedWorldBridgeScript(), CefString(), 0, result, ex);
                context->Exit();
            }
            return;
        }

        installPrivacyProtectionsIfNeeded(browser, frame, context);

        if (!context->Enter()) return;

        static const char* kMediaGateJS = R"JS(
          (function(initialDeferMedia) {
            if (window.__sxMediaGateInstalled) {
              if (typeof window.__sxSetDeferMedia === 'function') window.__sxSetDeferMedia(!!initialDeferMedia);
              return;
            }
            window.__sxMediaGateInstalled = true;
            let sxDeferMedia = !!initialDeferMedia;
            const deferredMedia = new Set(), deferredAutoplay = new Set(), pendingPlayResolvers = new Map();
            const origPlay = (typeof HTMLMediaElement !== 'undefined' && HTMLMediaElement.prototype && typeof HTMLMediaElement.prototype.play === 'function') ? HTMLMediaElement.prototype.play : null;
            const origPause = (typeof HTMLMediaElement !== 'undefined' && HTMLMediaElement.prototype && typeof HTMLMediaElement.prototype.pause === 'function') ? HTMLMediaElement.prototype.pause : null;
            const origAutoplayDesc = (typeof HTMLMediaElement !== 'undefined' && HTMLMediaElement.prototype) ? Object.getOwnPropertyDescriptor(HTMLMediaElement.prototype, 'autoplay') : null;
            const origSetAttr = (typeof Element !== 'undefined' && Element.prototype) ? Element.prototype.setAttribute : null;
            function isMediaEl(el) { return !!(el && (el.tagName === 'VIDEO' || el.tagName === 'AUDIO')); }
            function suppressMedia(el, forceRecord) {
              if (!isMediaEl(el)) return;
              let hadAutoplay = false;
              try { if (el.hasAttribute && el.hasAttribute('autoplay')) { hadAutoplay = true; el.removeAttribute('autoplay'); } } catch (_) {}
              try { if (origAutoplayDesc && origAutoplayDesc.get && origAutoplayDesc.get.call(el)) { hadAutoplay = true; if (origAutoplayDesc.set) origAutoplayDesc.set.call(el, false); } } catch (_) {}
              if (hadAutoplay) { try { deferredAutoplay.add(el); } catch (_) {} }
              let wasPlaying = false;
              try { wasPlaying = !el.paused; } catch (_) {}
              if (forceRecord || hadAutoplay || wasPlaying) { try { deferredMedia.add(el); } catch (_) {} }
              if (wasPlaying || forceRecord || hadAutoplay) { try { if (origPause) origPause.call(el); else el.pause(); } catch (_) {} }
            }
            function scanDocumentMedia() {
              if (!sxDeferMedia || typeof document === 'undefined' || !document.querySelectorAll) return;
              try { const list = document.querySelectorAll('video, audio'); for (let i = 0; i < list.length; i++) suppressMedia(list[i], false); } catch (_) {}
            }
            if (origPlay) {
              const gatedPlay = function() {
                if (sxDeferMedia) {
                  suppressMedia(this, true);
                  const selfEl = this;
                  return new Promise(function(resolve, reject) {
                    let list = pendingPlayResolvers.get(selfEl);
                    if (!list) { list = []; pendingPlayResolvers.set(selfEl, list); }
                    list.push([resolve, reject]);
                  });
                }
                return origPlay.apply(this, arguments);
              };
              try { Object.defineProperty(HTMLMediaElement.prototype, 'play', { value: gatedPlay, configurable: true, writable: true }); }
              catch (_) { HTMLMediaElement.prototype.play = gatedPlay; }
            }
            if (origAutoplayDesc && origAutoplayDesc.set && origAutoplayDesc.get) {
              try {
                Object.defineProperty(HTMLMediaElement.prototype, 'autoplay', {
                  configurable: true, enumerable: origAutoplayDesc.enumerable,
                  get: function() { if (sxDeferMedia && deferredAutoplay.has(this)) return true; return origAutoplayDesc.get.call(this); },
                  set: function(v) { if (sxDeferMedia && v) { try { deferredAutoplay.add(this); deferredMedia.add(this); } catch (_) {} return origAutoplayDesc.set.call(this, false); } return origAutoplayDesc.set.call(this, v); }
                });
              } catch (_) {}
            }
            if (origSetAttr) {
              try {
                Element.prototype.setAttribute = function(name, value) {
                  if (sxDeferMedia && isMediaEl(this) && String(name).toLowerCase() === 'autoplay') {
                    try { deferredAutoplay.add(this); deferredMedia.add(this); } catch (_) {}
                    return;
                  }
                  return origSetAttr.apply(this, arguments);
                };
              } catch (_) {}
            }
            const onMediaEvent = function(ev) { if (!sxDeferMedia) return; const t = ev && ev.target; if (!isMediaEl(t)) return; suppressMedia(t, ev.type === 'play' || ev.type === 'playing'); };
            ['play', 'playing', 'loadedmetadata', 'canplay'].forEach(ev => document.addEventListener(ev, onMediaEvent, true));
            let observer = null;
            function syncObserver() {
              if (sxDeferMedia) {
                if (!observer && typeof MutationObserver === 'function' && document) {
                  try {
                    observer = new MutationObserver(function(mutations) {
                      if (!sxDeferMedia) return;
                      for (let i = 0; i < mutations.length; i++) {
                        const m = mutations[i];
                        if (m.type === 'attributes') { suppressMedia(m.target, false); continue; }
                        const added = m.addedNodes;
                        if (!added) continue;
                        for (let j = 0; j < added.length; j++) {
                          const n = added[j];
                          if (!n || n.nodeType !== 1) continue;
                          if (isMediaEl(n)) suppressMedia(n, false);
                          if (n.querySelectorAll) { const sub = n.querySelectorAll('video, audio'); for (let k = 0; k < sub.length; k++) suppressMedia(sub[k], false); }
                        }
                      }
                    });
                    observer.observe(document, { childList: true, subtree: true, attributes: true, attributeFilter: ['autoplay'] });
                  } catch (_) {}
                }
                scanDocumentMedia();
              } else if (observer) { try { observer.disconnect(); } catch (_) {} observer = null; }
            }
            syncObserver();
            window.__sxSetDeferMedia = function(defer) {
              const next = !!defer;
              if (sxDeferMedia === next) { if (sxDeferMedia) scanDocumentMedia(); return; }
              sxDeferMedia = next;
              syncObserver();
              if (!sxDeferMedia) {
                const autoList = Array.from(deferredAutoplay); deferredAutoplay.clear();
                for (let i = 0; i < autoList.length; i++) { const el = autoList[i]; if (!el || !el.isConnected) continue; try { if (origAutoplayDesc && origAutoplayDesc.set) origAutoplayDesc.set.call(el, true); } catch (_) {} }
                const list = Array.from(deferredMedia); deferredMedia.clear();
                for (let i = 0; i < list.length; i++) {
                  const el = list[i], waiters = pendingPlayResolvers.get(el); pendingPlayResolvers.delete(el);
                  if (!el || !el.isConnected) { if (waiters) waiters.forEach(w => { try { w[0](); } catch (_) {} }); continue; }
                  try {
                    const p = origPlay ? origPlay.call(el) : el.play();
                    if (p && typeof p.then === 'function') p.then(v => { if (waiters) waiters.forEach(w => { try { w[0](v); } catch (_) {} }); }, e => { if (waiters) waiters.forEach(w => { try { w[1](e); } catch (_) {} }); });
                    else if (waiters) waiters.forEach(w => { try { w[0](p); } catch (_) {} });
                  } catch (err) { if (waiters) waiters.forEach(w => { try { w[1](err); } catch (_) {} }); }
                }
                pendingPlayResolvers.forEach(waiters => waiters.forEach(w => { try { w[0](); } catch (_) {} }));
                pendingPlayResolvers.clear();
              }
            };
          })
        )JS";
        {
            CefRefPtr<CefV8Value> installer;
            CefRefPtr<CefV8Exception> ex;
            bool deferMedia = false;
            if (auto it = deferMediaByBrowser_.find(browser->GetIdentifier()); it != deferMediaByBrowser_.end())
                deferMedia = it->second;
            if (context->Eval(kMediaGateJS, CefString(), 0, installer, ex) && installer && installer->IsFunction()) {
                CefV8ValueList args;
                args.push_back(CefV8Value::CreateBool(deferMedia));
                installer->ExecuteFunction(nullptr, args);
            }
        }

        auto invokeWithFn = [&](const std::string& script, const char* fnName, std::optional<bool> extraBool = std::nullopt) {
            CefRefPtr<CefV8Value> installer;
            CefRefPtr<CefV8Exception> ex;
            if (context->Eval(script, CefString(), 0, installer, ex) && installer && installer->IsFunction()) {
                CefV8ValueList args;
                args.push_back(CefV8Value::CreateFunction(fnName, new SafariumRenderV8Handler(frame)));
                if (extraBool.has_value()) {
                    args.push_back(CefV8Value::CreateBool(*extraBool));
                }
                installer->ExecuteFunction(nullptr, args);
            }
        };

        bool offscreenShell = false;
        if (auto it = offscreenShellByBrowser_.find(browser->GetIdentifier()); it != offscreenShellByBrowser_.end()) {
            offscreenShell = it->second;
        }
        invokeWithFn(audibleTrackerScript(), "reportAudible");
        invokeWithFn(fullscreenHooksScript(), "reportNativeVideo", offscreenShell);
        {
            CefRefPtr<CefV8Value> installer;
            CefRefPtr<CefV8Exception> ex;
            if (context->Eval(pipPageControllerScript(), CefString(), 0, installer, ex) &&
                installer && installer->IsFunction()) {
                CefRefPtr<SafariumRenderV8Handler> handler = new SafariumRenderV8Handler(frame);
                CefV8ValueList args;
                args.push_back(CefV8Value::CreateFunction("reportPipEvent", handler));
                args.push_back(CefV8Value::CreateFunction("pushPipFrame", handler));
                installer->ExecuteFunction(nullptr, args);
            }
        }
        if (extensionPopupBrowsers_.find(browser->GetIdentifier()) == extensionPopupBrowsers_.end()) {
            invokeWithFn(webElementsScript(), "reportNativeVideo");
        }
        if (frame->IsMain()) {
#if defined(__APPLE__)
            if (extensionPopupBrowsers_.find(browser->GetIdentifier()) == extensionPopupBrowsers_.end()) {
                constexpr auto kSuppressRootOverscrollJS = R"JS((function() {
                  function apply() {
                    const root = document.documentElement;
                    if (!root || document.getElementById('__sx-overscroll-lock')) return;
                    const st = document.createElement('style');
                    st.id = '__sx-overscroll-lock';
                    st.textContent = ':where(:root, body) { overscroll-behavior-y: none; }';
                    (document.head || root).appendChild(st);
                  }
                  if (document.documentElement) apply();
                  else document.addEventListener('DOMContentLoaded', apply, { once: true });
                })())JS";
                CefRefPtr<CefV8Value> rv;
                CefRefPtr<CefV8Exception> rex;
                context->Eval(kSuppressRootOverscrollJS, CefString(), 0, rv, rex);
            }
#endif
            // Keep individual raw literals below the MSVC C2026 size limit.
            constexpr auto scrollTelemetry = R"JS((function(report, spaceScroll) {
              let target = null, pending = false, previous = '', inner = [], activeOverlayEl = null;
              const documentRoot = () => document.scrollingElement || document.documentElement;
              const modalHintRe = /(lightbox|modal|viewer|gallery|fancybox|pswp|dialog|backdrop|scrim|overlay)/i;
              function parseAlpha(bg) {
                if (!bg || bg === 'transparent' || bg === 'rgba(0, 0, 0, 0)') return 0;
                const slash = bg.match(/\/\s*([0-9.]+%?)\s*\)/);
                if (slash) {
                  const v = parseFloat(slash[1]);
                  return Number.isFinite(v) ? (slash[1].endsWith('%') ? v / 100 : v) : 1;
                }
                const m = bg.match(/rgba?\(([^)]+)\)/i);
                if (m) {
                  const parts = m[1].trim().split(/[\s,]+/).filter(Boolean);
                  if (parts.length >= 4) {
                    const a = parseFloat(parts[3]);
                    return Number.isFinite(a) ? a : 1;
                  }
                  return 1;
                }
                return bg !== 'none' ? 1 : 0;
              }
              let overlayDirty = true, cachedOverlay = false;
              function composedParent(node) {
                if (!node) return null;
                if (node.parentElement) return node.parentElement;
                const root = node.getRootNode && node.getRootNode();
                return (root && root.host instanceof Element) ? root.host : null;
              }
              function composedContains(container, node) {
                if (!container || !node) return false;
                let cur = node, hops = 0;
                while (cur && hops++ < 64) {
                  if (cur === container) return true;
                  if (container.contains && container.contains(cur)) return true;
                  cur = composedParent(cur);
                }
                return false;
              }
              function isOverlayStillOpen(el) {
                if (!el || !el.isConnected) return false;
                if (el.tagName === 'DIALOG' && !el.open) return false;
                if (el.hasAttribute('hidden') || el.getAttribute('aria-hidden') === 'true') return false;
                const cs = getComputedStyle(el);
                if (cs.display === 'none' || cs.visibility === 'hidden' || parseFloat(cs.opacity || '1') <= 0.05) return false;
                const r = el.getBoundingClientRect();
                const minDim = el.tagName === 'DIALOG' ? 60 : 120;
                return r.width >= minDim && r.height >= minDim;
              }
              function collectHitChain(x, y) {
                const out = [];
                const seen = new Set();
                function walk(root) {
                  if (!root || typeof root.elementsFromPoint !== 'function') return;
                  let list;
                  try { list = root.elementsFromPoint(x, y); } catch (_) { return; }
                  for (const el of list) {
                    if (!el || seen.has(el)) continue;
                    seen.add(el);
                    out.push(el);
                    if (el.shadowRoot) walk(el.shadowRoot);
                  }
                }
                walk(document);
                return out;
              }
              function hasContentBehindInChain(layer, chain) {
                let seenLayer = false;
                for (const item of chain) {
                  if (!item || item === document.documentElement || item === document.body) continue;
                  if (!seenLayer) {
                    if (item === layer || composedContains(layer, item) || composedContains(item, layer)) seenLayer = true;
                    continue;
                  }
                  if (!composedContains(layer, item) && !composedContains(item, layer)) {
                    const ir = item.getBoundingClientRect();
                    if (ir.width >= 80 && ir.height >= 40) return true;
                  }
                }
                return false;
              }
              function hasSiblingPageContent(layer, allowGeneralSibling) {
                let cur = layer, hops = 0;
                while (cur && cur !== document.body && cur !== document.documentElement && hops++ < 12) {
                  const parent = cur.parentNode;
                  const children = parent && parent.children;
                  if (children && children.length > 1) {
                    for (const sib of children) {
                      if (!sib || sib === cur) continue;
                      if (/^(SCRIPT|STYLE|LINK|NOSCRIPT|TEMPLATE)$/.test(sib.tagName)) continue;
                      const sr = sib.getBoundingClientRect();
                      if (sr.width < 160 || sr.height < 100) continue;
                      if (allowGeneralSibling) return true;
                      if (sib.hasAttribute('inert') || sib.getAttribute('aria-hidden') === 'true') return true;
                      if (getComputedStyle(sib).pointerEvents === 'none') return true;
                    }
                  }
                  const next = composedParent(cur);
                  if (!next || next === document.body || next === document.documentElement) break;
                  const nr = next.getBoundingClientRect();
                  const ncs = getComputedStyle(next);
                  const nextIsWrapper = (nr.width === 0 && nr.height === 0) ||
                    ncs.display === 'contents' || ncs.position === 'fixed' ||
                    (children && children.length <= 2);
                  if (!nextIsWrapper) break;
                  cur = next;
                }
                return false;
              }
              function detectOverlay(scale) {
                if (activeOverlayEl) {
                  if (isOverlayStillOpen(activeOverlayEl)) { cachedOverlay = true; overlayDirty = false; return true; }
                  activeOverlayEl = null; cachedOverlay = false; overlayDirty = true;
                }
                if (!overlayDirty) return cachedOverlay;
                overlayDirty = false;
                const vv = window.visualViewport;
                const vw = Math.max(1, (vv && vv.width) || innerWidth), vh = Math.max(1, (vv && vv.height) || innerHeight);
                const topChain = collectHitChain(vw * 0.5, Math.min(12, vh * 0.05));
                const midChain = collectHitChain(vw * 0.5, vh * 0.5);
                const sideChain = collectHitChain(Math.min(120, vw * 0.2), Math.min(180, vh * 0.3));
                const seenCandidates = new Set();
                function checkChain(chain) {
                  for (const hitEl of chain) {
                    if (!(hitEl instanceof Element) || hitEl === document.documentElement || hitEl === document.body) continue;
                    let cur = hitEl, childPaints = false, childModalHint = false;
                    for (let hop = 0; cur instanceof Element && cur !== document.documentElement && cur !== document.body && hop < 16; hop++) {
                      const cs = getComputedStyle(cur);
                      if (cs.display === 'none' || cs.visibility === 'hidden' || parseFloat(cs.opacity || '1') <= 0.05) break;
                      const r = cur.getBoundingClientRect();
                      const bgA = parseAlpha(cs.backgroundColor);
                      const hasBF = (cs.backdropFilter && cs.backdropFilter !== 'none') ||
                                    (cs.webkitBackdropFilter && cs.webkitBackdropFilter !== 'none');
                      const hasBgImg = !!(cs.backgroundImage && cs.backgroundImage !== 'none');
                      const isMedia = /^(IMG|VIDEO|CANVAS)$/.test(cur.tagName || '') && (r.width >= vw * 0.40 || r.height >= vh * 0.40);
                      if (bgA > 0.08 || hasBF || hasBgImg || isMedia) childPaints = true;
                      const ident = `${cur.tagName} ${cur.id || ''} ${typeof cur.className === 'string' ? cur.className : ''}`;
                      if (modalHintRe.test(ident)) childModalHint = true;
                      if (!seenCandidates.has(cur)) {
                        const isOpenDialogEl = cur.tagName === 'DIALOG' && cur.open;
                        let dialogBackdropTinted = false;
                        if (isOpenDialogEl) {
                          try {
                            const bcs = getComputedStyle(cur, '::backdrop');
                            dialogBackdropTinted = parseAlpha(bcs.backgroundColor) > 0.08 ||
                              (bcs.backdropFilter && bcs.backdropFilter !== 'none') ||
                              (bcs.webkitBackdropFilter && bcs.webkitBackdropFilter !== 'none');
                          } catch (_) {}
                        }
                        const role = String(cur.getAttribute('role') || '').toLowerCase();
                        const ariaModal = cur.getAttribute('aria-modal') === 'true';
                        const isDialog = isOpenDialogEl || role === 'dialog' || role === 'alertdialog' || ariaModal;
                        const isFixedLayer = cs.position === 'fixed' || isDialog;
                        if (isFixedLayer) {
                          seenCandidates.add(cur);
                          const coversViewport = r.top <= 24 && r.left <= 36 && r.width >= vw * 0.72 && r.height >= vh * 0.65;
                          if ((coversViewport || (isOpenDialogEl && dialogBackdropTinted)) &&
                              (childPaints || dialogBackdropTinted || isDialog || childModalHint)) {
                            const behindInHits = hasContentBehindInChain(cur, topChain) ||
                                                 hasContentBehindInChain(cur, midChain) ||
                                                 hasContentBehindInChain(cur, sideChain);
                            const behindInDom = hasSiblingPageContent(cur, isDialog || childModalHint);
                            if (behindInHits || behindInDom) {
                              activeOverlayEl = cur;
                              cachedOverlay = true;
                              return true;
                            }
                          }
                        }
                      }
                      cur = composedParent(cur);
                    }
                  }
                  return false;
                }
                if (checkChain(topChain) || checkChain(midChain)) return true;
                cachedOverlay = false;
                return false;
              }
)JS" R"JS(              function setTarget(node) {
                // A probe supersedes any throttled pointerover. Rebuild even
                // for the same leaf since a layout change can move the scroller.
                pendingPointerNode = null;
                target = node;
                for (const {el} of inner) el.removeEventListener('scroll', schedule);
                inner = [];
                const root = documentRoot();
                for (let el = node; el instanceof Element && el !== root; el = el.assignedSlot || composedParent(el)) {
                  if (!el.isConnected) break;
                  // With visible root overflow the viewport scrolls for body.
                  if (el === document.body && getComputedStyle(root).overflowY === 'visible') break;
                  const style = getComputedStyle(el);
                  const scrollY = /auto|scroll|overlay/.test(style.overflowY);
                  const scrollX = /auto|scroll|overlay/.test(style.overflowX);
                  if (scrollY || scrollX) {
                    inner.push({el,scrollY,scrollX});
                    // A shadow tree's scroll events never reach window.
                    if (el.getRootNode() !== document) el.addEventListener('scroll', schedule, {passive:true});
                  }
                }
              }
              function probe(x, y) {
                let node = document.elementFromPoint(x,y);
                for (let depth = 0; node && node.shadowRoot && depth < 64; ++depth) {
                  const nested = node.shadowRoot.elementFromPoint(x,y);
                  if (!nested || nested === node) break;
                  node = nested;
                }
                setTarget(node);
                emit();
              }
              function elementPaints(el, cs) {
                if (!el || !cs) return false;
                if (parseAlpha(cs.backgroundColor) > 0.04) return true;
                if (cs.backgroundImage && cs.backgroundImage !== 'none') return true;
                if ((cs.backdropFilter && cs.backdropFilter !== 'none') ||
                    (cs.webkitBackdropFilter && cs.webkitBackdropFilter !== 'none')) return true;
                if (parseFloat(cs.borderBottomWidth || '0') > 0 && parseAlpha(cs.borderBottomColor) > 0.04) return true;
                if (parseFloat(cs.borderTopWidth || '0') > 0 && parseAlpha(cs.borderTopColor) > 0.04) return true;
                if (cs.boxShadow && cs.boxShadow !== 'none') return true;
                const tag = el.tagName || '';
                if (/^(IMG|SVG|PATH|USE|CANVAS|VIDEO|INPUT|BUTTON|SELECT|TEXTAREA|A|IFRAME|HR)$/.test(tag)) return true;
                if (tag.indexOf('-') !== -1 && !el.shadowRoot && el.childElementCount === 0) return true;
                for (let n = el.firstChild; n; n = n.nextSibling) {
                  if (n.nodeType === 3 && n.nodeValue && /\S/.test(n.nodeValue)) return true;
                }
                return false;
              }
              function isFixedOrPinnedHeader(el, cs, vw, vh, maxTop) {
                if (!el || !cs) return false;
                const pos = cs.position;
                if (pos !== 'fixed' && pos !== 'sticky') return false;
                if (cs.display === 'none' || cs.visibility === 'hidden' || parseFloat(cs.opacity || '1') <= 0.05) return false;
                const r = el.getBoundingClientRect();
                if (r.width < 12 || r.height < 12 || r.bottom <= 4 || r.top > maxTop) return false;
                if (r.width >= vw * 0.85 && r.height >= vh * 0.72) return false;
                if (pos === 'fixed') return true;
                const stTop = parseFloat(cs.top);
                if (!Number.isFinite(stTop) || stTop < -2 || stTop > maxTop) return false;
                if (r.top < stTop - 3 || r.top > stTop + 3) return false;
                let container = composedParent(el);
                while (container && container !== document.body && container !== document.documentElement) {
                  const pcs = getComputedStyle(container);
                  if (pcs.display !== 'contents' && pcs.display !== 'inline') {
                    const pr = container.getBoundingClientRect();
                    if (pr.bottom <= r.bottom + 3 && pr.height <= r.height + 6) return false;
                    break;
                  }
                  container = composedParent(container);
                }
                return true;
              }
              function fixedMaskInfo(el, cache) {
                let info = cache.get(el);
                if (!info) {
                  const cs = getComputedStyle(el);
                  const hidden = cs.display === 'none' || cs.visibility === 'hidden' || parseFloat(cs.opacity || '1') <= 0.05;
                  const pos = hidden ? null : cs.position;
                  info = {cs, hidden, parent: composedParent(el),
                          pinned: pos === 'fixed' || pos === 'sticky', paints: !hidden && elementPaints(el, cs)};
                  cache.set(el, info);
                }
                return info;
              }
              function findFixedRectFromNode(el, vw, vh, cache, maxTop) {
                let cur = el, hops = 0, paintEl = null;
                while (cur && cur !== document.body && cur !== document.documentElement && hops++ < 28) {
                  const info = fixedMaskInfo(cur, cache);
                  if (info.hidden) return null;
                  if (info.paints) paintEl = cur;
                  if (info.pinned && isFixedOrPinnedHeader(cur, info.cs, vw, vh, maxTop)) {
                    return paintEl ? paintEl.getBoundingClientRect() : null;
                  }
                  cur = info.parent;
                }
                return null;
              }
              function hitTestFixedRect(root, x, y, vw, vh, seen, cache, maxTop = 46) {
                if (!root || typeof root.elementsFromPoint !== 'function') return {state: 0};
                let list;
                try { list = root.elementsFromPoint(x, y); } catch (_) { return {state: 0}; }
                for (const el of list) {
                  if (!el || seen.has(el) || el === document.documentElement || el === document.body) continue;
                  seen.add(el);
                  const info = fixedMaskInfo(el, cache);
                  if (info.hidden) continue;
                  if (el.shadowRoot) {
                    const sub = hitTestFixedRect(el.shadowRoot, x, y, vw, vh, seen, cache, maxTop);
                    if (sub.state !== 0) return sub;
                  }
                  const fixedRect = findFixedRectFromNode(el, vw, vh, cache, maxTop);
                  if (fixedRect) return {state: 1, rect: fixedRect};
                  if (info.paints) return {state: -1};
                }
                return {state: 0};
              }
              function detectFixedTopMask() {
                const vw = Math.max(1, innerWidth), vh = Math.max(1, innerHeight);
                let lo = 0, hi = 0, fixedH = 0;
                // Hit tests revisit the same ancestors. Share style and paint checks
                // only for this synchronous scan so the next one sees any DOM changes.
                const cache = new Map();
                const xs = [0.5, 0.05, 0.95, 0.16, 0.84, 0.28, 0.72, 0.39, 0.61, 0.10, 0.90, 0.22, 0.78, 0.34, 0.66];
                const ys = [6, 26];
                for (const y of ys) {
                  if (y >= vh) continue;
                  for (const xf of xs) {
                    const col = Math.min(63, Math.floor(xf * 64));
                    const already = col < 32 ? ((lo & (1 << col)) !== 0) : ((hi & (1 << (col - 32))) !== 0);
                    if (already) continue;
                    const res = hitTestFixedRect(document, xf * vw, y, vw, vh, new Set(), cache);
                    if (res.state === 1 && res.rect) {
                      const c0 = Math.max(0, Math.min(63, Math.floor((res.rect.left / vw) * 64)));
                      const c1 = Math.max(0, Math.min(63, Math.floor(((res.rect.right - 0.5) / vw) * 64)));
                      for (let c = c0; c <= c1; ++c) {
                        if (c < 32) lo = (lo | (1 << c)) >>> 0;
                        else hi = (hi | (1 << (c - 32))) >>> 0;
                      }
                      if (res.rect.top <= 16 && res.rect.width >= vw * 0.5 && res.rect.bottom >= 16 && res.rect.bottom <= 180) {
                        if (res.rect.bottom > fixedH) fixedH = res.rect.bottom;
                      }
                      if (lo === 0xFFFFFFFF && hi === 0xFFFFFFFF) {
                        // Full horizontal coverage can be just the first navigation row.
                        // Follow adjoining wide pinned rows, never the scrolling card below.
                        for (let n = 0; n < 2 && fixedH > 0 && fixedH + 4 < Math.min(vh, 180); ++n) {
                          const next = hitTestFixedRect(document, vw / 2, fixedH + 4, vw, vh, new Set(), cache, fixedH + 1);
                          const r = next.rect;
                          if (!r || r.width < vw * 0.5 || r.top > fixedH + 1 || r.bottom <= fixedH || r.bottom > 180) break;
                          fixedH = r.bottom;
                        }
                        return [lo, hi, Math.round(fixedH)];
                      }
                    }
                  }
                }
                return [lo >>> 0, hi >>> 0, Math.round(fixedH)];
              }
)JS" R"JS(
              let cachedFixedMaskLo = 0, cachedFixedMaskHi = 0, cachedFixedHeaderH = 0, fixedMaskDirty = true, fixedMaskForce = true;
              let lastFixedMaskY = -1e9, lastFixedMaskAt = -1e9;
              let hiddenDirty = false, overlayThrottleTimer = 0, lastPointerTargetAt = -1e9, pointerThrottleTimer = 0, pendingPointerNode = null;
              function emit() {
                pending = false;
                if (document.hidden) { hiddenDirty = true; return; }
                const root = documentRoot();
                if (!root) return;
                const vv = window.visualViewport;
                const scale = vv ? vv.scale : 1;
                const y = Math.max(0, root.scrollTop + (vv && scale > 1 ? vv.offsetTop : 0));
                const x = Math.max(0, root.scrollLeft + (vv && scale > 1 ? vv.offsetLeft : 0));
                let up = false, down = false, left = x > 1;
                let right = root.scrollLeft + root.clientWidth < root.scrollWidth - 1;
                for (const {el,scrollY,scrollX} of inner) {
                  if (!el.isConnected) continue;
                  if (scrollY && el.scrollHeight > el.clientHeight + 1) {
                    up = up || el.scrollTop > 1;
                    down = down || el.scrollTop + el.clientHeight < el.scrollHeight - 1;
                  }
                  if (scrollX && el.scrollWidth > el.clientWidth + 1) {
                    left = left || el.scrollLeft > 1;
                    right = right || el.scrollLeft + el.clientWidth < el.scrollWidth - 1;
                  }
                }
                if (overlayDirty) fixedMaskDirty = true;
                const overlay = detectOverlay(scale);
                let fixedLo = cachedFixedMaskLo, fixedHi = cachedFixedMaskHi, fixedHeaderH = cachedFixedHeaderH;
                if (scale <= 1.005 && !overlay) {
                  const nowMask = performance.now();
                  const scrollMoved = Math.abs(y - lastFixedMaskY) >= 12 && (nowMask - lastFixedMaskAt) >= 80;
                  const dirtyReady = fixedMaskDirty && (fixedMaskForce || (nowMask - lastFixedMaskAt) >= 180);
                  if (dirtyReady || scrollMoved) {
                    const fixedMask = detectFixedTopMask();
                    fixedLo = cachedFixedMaskLo = fixedMask[0];
                    fixedHi = cachedFixedMaskHi = fixedMask[1];
                    fixedHeaderH = cachedFixedHeaderH = fixedMask[2] || 0;
                    fixedMaskDirty = false;
                    fixedMaskForce = false;
                    lastFixedMaskY = y;
                    lastFixedMaskAt = nowMask;
                  }
                } else {
                  fixedHeaderH = !overlay && vv ? Math.max(0, cachedFixedHeaderH - vv.offsetTop) : 0;
                }
                const metrics = [y, Math.max(root.scrollHeight, innerHeight), scale, false, innerHeight, up, down, left, right, false, x, false, overlay, fixedLo, fixedHi, fixedHeaderH];
                const key = metrics.join(',');
                if (key !== previous) { previous = key; report(...metrics); }
              }
              function schedule() {
                if (document.hidden) { hiddenDirty = true; return; }
                if (!pending) { pending = true; requestAnimationFrame(emit); }
              }
              function scheduleOverlay(immediate) {
                overlayDirty = true;
                if (immediate) fixedMaskForce = true;
                if (document.hidden) { hiddenDirty = true; return; }
                if (immediate) {
                  if (overlayThrottleTimer) { clearTimeout(overlayThrottleTimer); overlayThrottleTimer = 0; }
                  schedule();
                  return;
                }
                if (!overlayThrottleTimer) {
                  overlayThrottleTimer = setTimeout(() => { overlayThrottleTimer = 0; schedule(); }, 180);
                }
              }
              function scheduleInteractive() { scheduleOverlay(true); setTimeout(() => scheduleOverlay(true), 60); setTimeout(() => scheduleOverlay(true), 200); }
              document.addEventListener('visibilitychange', () => {
                if (!document.hidden && hiddenDirty) { hiddenDirty = false; scheduleOverlay(true); }
              }, {passive:true});
              addEventListener('scroll', schedule, {passive:true,capture:true});
              addEventListener('resize', () => scheduleOverlay(true), {passive:true});
              addEventListener('click', scheduleInteractive, {passive:true,capture:true});
              addEventListener('pointerup', scheduleInteractive, {passive:true,capture:true});
              addEventListener('keydown', scheduleInteractive, {passive:true,capture:true});
)JS" R"JS(
              // Let site shortcuts and focused controls consume the key first.
              // Deliver page scrolling through the same glide as the Mac helper.
              function ownsKey(el) {
                if (!el || el === document.body || el === document.documentElement) return false;
                if (el.isContentEditable || /^(INPUT|TEXTAREA|SELECT|OPTION|BUTTON|SUMMARY|VIDEO|AUDIO)$/.test(el.tagName)) return true;
                return /^(textbox|searchbox|combobox|listbox|option|button|checkbox|radio|switch|menuitem|menuitemcheckbox|menuitemradio|slider|spinbutton|tab|treeitem)$/.test(el.getAttribute?.('role') || '');
              }
              if (typeof spaceScroll === 'function') addEventListener('keydown', e => {
                if (!e.isTrusted || e.defaultPrevented || e.metaKey || e.ctrlKey || e.altKey) return;
                const space = e.code === 'Space' || e.key === ' ';
                const up = e.key === 'ArrowUp' || e.code === 'ArrowUp';
                if (!space && (e.shiftKey || (!up && e.key !== 'ArrowDown' && e.code !== 'ArrowDown'))) return;
                if (document.designMode === 'on' || ownsKey(document.activeElement) || ownsKey(e.composedPath?.()[0] || e.target)) return;
                probe(innerWidth / 2, innerHeight / 2);
                // Keep Chromium's native handling for nested scroll targets.
                if (inner.some(({el,scrollY}) => scrollY && el.scrollHeight > el.clientHeight + 1)) return;
                e.preventDefault();
                spaceScroll(up || e.shiftKey ? 1 : -1, !!e.repeat, .5, .5, !space);
              });
              addEventListener('popstate', scheduleInteractive, {passive:true});
              addEventListener('hashchange', scheduleInteractive, {passive:true});
              addEventListener('transitionend', () => scheduleOverlay(false), {passive:true,capture:true});
              addEventListener('animationend', () => scheduleOverlay(false), {passive:true,capture:true});
              addEventListener('pointerover', e => {
                if (document.hidden) return;
                const node = e.composedPath()[0];
                if (node === target) { pendingPointerNode = null; return; }
                const now = performance.now();
                if (now - lastPointerTargetAt >= 45) {
                  lastPointerTargetAt = now;
                  setTarget(node);
                  schedule();
                } else {
                  pendingPointerNode = node;
                  if (!pointerThrottleTimer) {
                    pointerThrottleTimer = setTimeout(() => {
                      pointerThrottleTimer = 0;
                      const n = pendingPointerNode; pendingPointerNode = null;
                      if (n && n !== target) { lastPointerTargetAt = performance.now(); setTarget(n); schedule(); }
                    }, 45);
                  }
                }
              }, {passive:true,capture:true});
              if (visualViewport) { visualViewport.addEventListener('resize',schedule); visualViewport.addEventListener('scroll',schedule); }
              const observer = new ResizeObserver(() => scheduleOverlay(false));
              if (document.documentElement) {
                observer.observe(document.documentElement);
                new MutationObserver(mutations => {
                  if (document.hidden) { hiddenDirty = true; overlayDirty = true; return; }
                  let urgent = false;
                  for (let i = 0; i < mutations.length; ++i) {
                    const m = mutations[i];
                    if (m.attributeName === 'open' || m.attributeName === 'aria-modal' ||
                        (m.target && m.target.tagName === 'DIALOG')) { urgent = true; break; }
                  }
                  scheduleOverlay(urgent);
                }).observe(document.documentElement, {
                  childList: true, subtree: true, attributes: true,
                  attributeFilter: ['open', 'style', 'class', 'hidden', 'aria-hidden', 'aria-modal', 'inert']
                });
              }
              if (document.body) observer.observe(document.body);
              else document.addEventListener('DOMContentLoaded', () => { if (document.body) observer.observe(document.body); schedule(); }, {once:true});
              addEventListener('load', schedule, {once:true});
              schedule();
              return [probe, y => { window.scrollTo({top:Math.max(0,y),behavior:'instant'}); schedule(); }];
            }))JS";
            CefRefPtr<CefV8Value> installer;
            CefRefPtr<CefV8Exception> ex;
            if (context->Eval(scrollTelemetry, CefString(), 0, installer, ex) && installer && installer->IsFunction()) {
                CefRefPtr<SafariumRenderV8Handler> handler = new SafariumRenderV8Handler(frame);
                CefV8ValueList args{CefV8Value::CreateFunction("reportMetrics", handler)};
                if (!extensionPopupBrowsers_.contains(browser->GetIdentifier()))
                    args.push_back(CefV8Value::CreateFunction("spaceScroll", handler));
                auto hooks = installer->ExecuteFunction(nullptr, args);
                if (hooks && hooks->IsArray() && hooks->GetArrayLength() == 2) {
                    scrollHooks_[frame->GetIdentifier().ToString()] = {context, hooks->GetValue(0), hooks->GetValue(1)};
                }
            }
        }
        context->Exit();
    }

private:
    void installPrivacyProtectionsIfNeeded(CefRefPtr<CefBrowser> browser,
                                           CefRefPtr<CefFrame> frame,
                                           CefRefPtr<CefV8Context> context) {
        if (!browser || !frame || !context) return;
        const int bid = browser->GetIdentifier();
        if (extensionPopupBrowsers_.find(bid) != extensionPopupBrowsers_.end()) return;

        const std::string frameURL = frame->GetURL().ToString();
        if (isInternalScheme(frameURL)) return;

        CefRefPtr<CefFrame> mainFrame = browser->GetMainFrame();
        const std::string topURL =
            (frame->IsMain() || !mainFrame) ? frameURL : mainFrame->GetURL().ToString();
        if (isInternalScheme(topURL)) return;

        if (frame->IsMain()) {
            if (frameURL.empty() || startsWithCaseInsensitive(frameURL, "about:") || !isHttpScheme(frameURL))
                return;
        } else {
            if (!isHttpScheme(topURL)) return;
            if (!isHttpScheme(frameURL) &&
                !frameURL.empty() &&
                !startsWithCaseInsensitive(frameURL, "about:blank") &&
                !startsWithCaseInsensitive(frameURL, "about:srcdoc") &&
                !startsWithCaseInsensitive(frameURL, "blob:") &&
                !startsWithCaseInsensitive(frameURL, "data:")) {
                return;
            }
        }

        auto cfgIt = privacyConfigs_.find(bid);
        const RenderPrivacyConfig& cfg =
            (cfgIt != privacyConfigs_.end()) ? cfgIt->second : launchPrivacyConfig();
        const std::string& sessionSalt =
            cfg.sessionSalt.empty() ? defaultSessionSalt() : cfg.sessionSalt;

        const std::string topHost = extractHostFromURL(topURL);
        const std::string frameHost = extractHostFromURL(frameURL);
        bool siteProtectionsActive = (cfg.cbDefault == 0);
        if (!topHost.empty()) {
            if (cfg.disabledHosts.find(topHost) != cfg.disabledHosts.end()) {
                siteProtectionsActive = false;
            } else if (cfg.enabledHosts.find(topHost) != cfg.enabledHosts.end()) {
                siteProtectionsActive = true;
            }
        }
        const bool applyGpc = cfg.gpcEnabled;
        const bool applyFp =
            cfg.fpEnabled && (cfg.fpScope == 1 || cfg.isPrivate) && siteProtectionsActive;
        if (!applyGpc && !applyFp) return;

        std::string navNonce;
        if (frame->IsMain()) {
            navNonce = generateNavNonce();
            mainFrameNavNonces_[bid] = navNonce;
        } else {
            auto nit = mainFrameNavNonces_.find(bid);
            if (nit != mainFrameNavNonces_.end() && !nit->second.empty()) {
                navNonce = nit->second;
            } else {
                navNonce = generateNavNonce();
                mainFrameNavNonces_[bid] = navNonce;
            }
        }

        const std::string siteHost = !topHost.empty() ? topHost : (!frameHost.empty() ? frameHost : "local");
        const std::string siteReg = registrableDomain(siteHost);
        const std::string siteKey = !siteReg.empty() ? siteReg : siteHost;
        const std::string siteSeedStr = sessionSalt + "|" + siteKey;
        const std::string docSeedStr = siteSeedStr + "|" + navNonce;
        const bool mediaAllowedAudio =
            (cfg.micDefault == 2) || (!topHost.empty() && cfg.micAllowedHosts.count(topHost) > 0);
        const bool mediaAllowedVideo =
            (cfg.camDefault == 2) || (!topHost.empty() && cfg.camAllowedHosts.count(topHost) > 0);

        static const std::string kPrivacyJS = std::string(R"JS(
          (function(applyGpc, applyFp, fpLevel, siteSeedStr, docSeedStr, pageHost, frameHost, mediaAllowedAudio, mediaAllowedVideo, maskedVendor, maskedRenderer, reportFpEvent) {
            'use strict';

            function hashSeed32(str) {
              let h = 0x811c9dc5;
              for (let i = 0; i < str.length; i++) {
                h ^= str.charCodeAt(i);
                h = Math.imul(h, 0x01000193);
              }
              h ^= h >>> 16;
              h = Math.imul(h, 0x85ebca6b);
              h ^= h >>> 13;
              h = Math.imul(h, 0xc2b2ae35);
              h ^= h >>> 16;
              return (h >>> 0) || 0x9e3779b9;
            }

            function mulberry32(seed) {
              let a = seed >>> 0;
              return function() {
                a = (a + 0x6D2B79F5) >>> 0;
                let t = Math.imul(a ^ (a >>> 15), 1 | a);
                t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
                return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
              };
            }

            const siteSeed = hashSeed32(siteSeedStr || 'default');
            const docSeed = hashSeed32(docSeedStr || siteSeedStr || 'default');

            const reportedApis = new Set();
            function reportFp(api) {
              if (typeof reportFpEvent !== 'function') return;
              if (reportedApis.has(api)) return;
              reportedApis.add(api);
              try {
                reportFpEvent(JSON.stringify({
                  api: api,
                  pageHost: pageHost || '',
                  frameHost: frameHost || ''
                }));
              } catch (_) {}
            }

            const mediaGrantState = {
              audio: !!mediaAllowedAudio,
              video: !!mediaAllowedVideo
            };

            const patchedRealms = new WeakSet();
            const nativeStrings = new WeakMap();

            function farblePixels(data, width, height) {
              const total = (width | 0) * (height | 0);
              if (!data || total < 16 || data.length < total * 4) return false;
              const prng = mulberry32(
                (docSeed ^ Math.imul(width | 0, 0x9e3779b1) ^ Math.imul(height | 0, 0x85ebca6b)) >>> 0
              );
              const targetNudges = Math.min(8, Math.max(2, total >> 8));
              let nudged = 0;
              const visited = new Set();
              const maxProbes = Math.min(total, 128);
              for (let i = 0; i < maxProbes && nudged < targetNudges; i++) {
                const px = Math.floor(prng() * total);
                if (visited.has(px)) continue;
                visited.add(px);
                const off = px * 4;
                if (data[off + 3] > 0) {
                  const ch = Math.floor(prng() * 3);
                  const dir = prng() < 0.5 ? -1 : 1;
                  const v = data[off + ch];
                  data[off + ch] = (v + dir >= 0 && v + dir <= 255) ? (v + dir) : (v - dir);
                  nudged++;
                }
              }
              if (nudged === 0) {
                const stride = Math.max(1, Math.floor(total / 128));
                const start = Math.floor(prng() * stride);
                for (let px = start; px < total && nudged < targetNudges; px += stride) {
                  const off = px * 4;
                  if (data[off + 3] > 0) {
                    const ch = Math.floor(prng() * 3);
                    const dir = prng() < 0.5 ? -1 : 1;
                    const v = data[off + ch];
                    data[off + ch] = (v + dir >= 0 && v + dir <= 255) ? (v + dir) : (v - dir);
                    nudged++;
                  }
                }
              }
              if (nudged === 0 && total <= 131072) {
                for (let px = 0; px < total && nudged < 2; px++) {
                  const off = px * 4;
                  if (data[off + 3] > 0) {
                    const ch = Math.floor(prng() * 3);
                    const dir = prng() < 0.5 ? -1 : 1;
                    const v = data[off + ch];
                    data[off + ch] = (v + dir >= 0 && v + dir <= 255) ? (v + dir) : (v - dir);
                    nudged++;
                  }
                }
              }
              return nudged > 0;
            }

            function audioDeltaAt(channelSeed, idx) {
              let h = (channelSeed ^ Math.imul(idx | 0, 0x9e3779b1)) >>> 0;
              h ^= h >>> 16;
              h = Math.imul(h, 0x85ebca6b);
              h ^= h >>> 13;
              h = Math.imul(h, 0xc2b2ae35);
              h ^= h >>> 16;
              return (((h >>> 0) / 4294967296) - 0.5) * 2e-7;
            }

            function audioChannelParams(bufLen, ch) {
              const channelSeed = (docSeed ^ Math.imul(bufLen | 0, 0x9e3779b1) ^ Math.imul((ch | 0) + 1, 0x85ebca6b)) >>> 0;
              const stride = Math.max(1, Math.min(16, (bufLen | 0) >> 4));
              const start = (channelSeed >>> 0) % stride;
              return { channelSeed, stride, start };
            }

            function hasNonZeroSamples(arr) {
              const checkStep = Math.max(1, Math.floor(arr.length / 256));
              for (let i = 0; i < arr.length; i += checkStep) {
                if (arr[i] !== 0) return true;
              }
              return false;
            }

            function installIntoRealm(win) {
              if (!win) return;
              let realmObject = null;
              let realmFunction = null;
              try {
                realmObject = win.Object;
                realmFunction = win.Function;
                if (!realmObject || !realmFunction) return;
                if (patchedRealms.has(realmObject)) return;
                patchedRealms.add(realmObject);
              } catch (_) {
                return;
              }

              const origFnToString = realmFunction.prototype.toString;

              function maskAsNative(fn, name, length) {
                try {
                  realmObject.defineProperty(fn, 'name', {
                    value: name,
                    writable: false,
                    enumerable: false,
                    configurable: true
                  });
                } catch (_) {}
                if (typeof length === 'number') {
                  try {
                    realmObject.defineProperty(fn, 'length', {
                      value: length,
                      writable: false,
                      enumerable: false,
                      configurable: true
                    });
                  } catch (_) {}
                }
                nativeStrings.set(fn, 'function ' + name + '() { [native code] }');
                return fn;
              }

              const wrappedToString = ({
                toString() {
                  if (typeof this === 'function' && nativeStrings.has(this)) {
                    return nativeStrings.get(this);
                  }
                  return origFnToString.call(this);
                }
              }).toString;
              maskAsNative(wrappedToString, 'toString', 0);

              try {
                realmObject.defineProperty(realmFunction.prototype, 'toString', {
                  value: wrappedToString,
                  writable: true,
                  enumerable: false,
                  configurable: true
                });
              } catch (_) {}

              function wrapMethod(proto, prop, impl) {
                if (!proto) return null;
                const desc = realmObject.getOwnPropertyDescriptor(proto, prop);
                if (!desc || typeof desc.value !== 'function') return null;
                const orig = desc.value;
                const wrapped = ({
                  [prop]() {
                    return impl.call(this, orig, arguments);
                  }
                })[prop];
                maskAsNative(wrapped, prop, orig.length);
                try {
)JS") + R"JS(                  realmObject.defineProperty(proto, prop, {
                    value: wrapped,
                    writable: desc.writable,
                    enumerable: desc.enumerable,
                    configurable: desc.configurable
                  });
                } catch (_) {}
                return orig;
              }

              function wrapGetter(proto, prop, impl) {
                if (!proto) return null;
                const desc = realmObject.getOwnPropertyDescriptor(proto, prop);
                if (!desc || typeof desc.get !== 'function') return null;
                const origGet = desc.get;
                const getterName = 'get ' + prop;
                const wrappedGet = ({
                  [getterName]() {
                    return impl.call(this, origGet);
                  }
                })[getterName];
                maskAsNative(wrappedGet, getterName, 0);
                try {
                  realmObject.defineProperty(proto, prop, {
                    get: wrappedGet,
                    set: desc.set,
                    enumerable: desc.enumerable,
                    configurable: desc.configurable
                  });
                } catch (_) {}
                return origGet;
              }

              function hookFrameElement(ctor) {
                const proto = ctor && ctor.prototype;
                if (!proto) return;
                wrapGetter(proto, 'contentWindow', function(origGet) {
                  const cw = origGet.call(this);
                  try {
                    if (cw && cw !== win) installIntoRealm(cw);
                  } catch (_) {}
                  return cw;
                });
                wrapGetter(proto, 'contentDocument', function(origGet) {
                  const cd = origGet.call(this);
                  try {
                    const cw = cd && cd.defaultView;
                    if (cw && cw !== win) installIntoRealm(cw);
                  } catch (_) {}
                  return cd;
                });
              }
              hookFrameElement(win.HTMLIFrameElement);
              hookFrameElement(win.HTMLFrameElement);
              hookFrameElement(win.HTMLObjectElement);

              const navCtor = win.Navigator;
              const navProto = navCtor ? navCtor.prototype : null;
              if (applyGpc && navProto) {
                const existingGpc = realmObject.getOwnPropertyDescriptor(navProto, 'globalPrivacyControl');
                const gpcGet = ({
                  ['get globalPrivacyControl']() {
                    if (!this || (!(this instanceof navCtor) &&
                        realmObject.prototype.toString.call(this) !== '[object Navigator]')) {
                      throw new win.TypeError('Illegal invocation');
                    }
                    return true;
                  }
                })['get globalPrivacyControl'];
                maskAsNative(gpcGet, 'get globalPrivacyControl', 0);
                try {
                  realmObject.defineProperty(navProto, 'globalPrivacyControl', {
                    get: gpcGet,
                    set: existingGpc ? existingGpc.set : undefined,
                    enumerable: true,
                    configurable: true
                  });
                } catch (_) {}
              }

              if (!applyFp) return;

              // --- 1. Canvas 2D & OffscreenCanvas Readback Farbling ---
              const MAX_FARBLE_PIXELS = 2048 * 2048;
              const htmlCanvasProto = win.HTMLCanvasElement ? win.HTMLCanvasElement.prototype : null;
              const ctx2dProto = win.CanvasRenderingContext2D ? win.CanvasRenderingContext2D.prototype : null;
              const canvasColorSpaces = new WeakMap();
              const origGetContext = wrapMethod(htmlCanvasProto, 'getContext', function(orig, args) {
                const ctx = orig.apply(this, args);
                if (ctx && args[0] === '2d' && typeof ctx.getContextAttributes === 'function') {
                  try {
                    const attrs = ctx.getContextAttributes();
                    if (attrs && attrs.colorSpace) {
                      canvasColorSpaces.set(this, attrs.colorSpace);
                    }
                  } catch (_) {}
                }
                return ctx;
              });
              const origDrawImage = ctx2dProto && typeof ctx2dProto.drawImage === 'function'
                ? ctx2dProto.drawImage : null;
              const origPutImageData = ctx2dProto && typeof ctx2dProto.putImageData === 'function'
                ? ctx2dProto.putImageData : null;
              const origGetImageData = wrapMethod(ctx2dProto, 'getImageData', function(orig, args) {
                const img = orig.apply(this, args);
                if (img && img.data && (img.width | 0) * (img.height | 0) >= 16) {
                  if (farblePixels(img.data, img.width, img.height)) {
                    reportFp('canvas');
                  }
                }
                return img;
              });

              function createCloneContext2d(clone, origGetCtx, colorSpace) {
                if (colorSpace) {
                  try {
                    const csCtx = origGetCtx.call(clone, '2d', { willReadFrequently: true, colorSpace: colorSpace });
                    if (csCtx) return csCtx;
                  } catch (_) {}
                }
                return origGetCtx.call(clone, '2d', { willReadFrequently: true });
              }

              function cloneAndFarbleCanvas(canvas, w, h) {
                const doc = canvas.ownerDocument || win.document;
                if (!doc || typeof doc.createElement !== 'function') return null;
                const clone = doc.createElement('canvas');
                clone.width = w;
                clone.height = h;
                const ctx = createCloneContext2d(clone, origGetContext, canvasColorSpaces.get(canvas));
                if (!ctx) return null;
                origDrawImage.call(ctx, canvas, 0, 0);
                const img = origGetImageData.call(ctx, 0, 0, w, h);
                if (!farblePixels(img.data, w, h)) return null;
                origPutImageData.call(ctx, img, 0, 0);
                return clone;
              }

              wrapMethod(htmlCanvasProto, 'toDataURL', function(orig, args) {
                let w = 0, h = 0;
                try { w = this.width | 0; h = this.height | 0; } catch (_) { return orig.apply(this, args); }
                const pxCount = w * h;
                if (w <= 0 || h <= 0 || pxCount < 16 || pxCount > MAX_FARBLE_PIXELS ||
                    !origGetContext || !origDrawImage || !origGetImageData || !origPutImageData) {
                  return orig.apply(this, args);
                }
                try {
                  const clone = cloneAndFarbleCanvas(this, w, h);
                  if (!clone) return orig.apply(this, args);
                  reportFp('canvas');
                  return orig.apply(clone, args);
                } catch (_) {
                  return orig.apply(this, args);
                }
              });

              wrapMethod(htmlCanvasProto, 'toBlob', function(orig, args) {
                let w = 0, h = 0;
                try { w = this.width | 0; h = this.height | 0; } catch (_) { return orig.apply(this, args); }
                const pxCount = w * h;
                if (w <= 0 || h <= 0 || pxCount < 16 || pxCount > MAX_FARBLE_PIXELS ||
                    !origGetContext || !origDrawImage || !origGetImageData || !origPutImageData) {
                  return orig.apply(this, args);
                }
                try {
                  const clone = cloneAndFarbleCanvas(this, w, h);
                  if (!clone) return orig.apply(this, args);
                  reportFp('canvas');
                  return orig.apply(clone, args);
                } catch (_) {
                  return orig.apply(this, args);
)JS" + R"JS(                }
              });

              const OrigOffscreenCanvas = win.OffscreenCanvas || null;
              if (OrigOffscreenCanvas) {
                const offProto = OrigOffscreenCanvas.prototype;
                const offCtxProto = win.OffscreenCanvasRenderingContext2D
                  ? win.OffscreenCanvasRenderingContext2D.prototype : null;
                const offColorSpaces = new WeakMap();
                const origOffGetContext = wrapMethod(offProto, 'getContext', function(orig, args) {
                  const ctx = orig.apply(this, args);
                  if (ctx && args[0] === '2d' && typeof ctx.getContextAttributes === 'function') {
                    try {
                      const attrs = ctx.getContextAttributes();
                      if (attrs && attrs.colorSpace) offColorSpaces.set(this, attrs.colorSpace);
                    } catch (_) {}
                  }
                  return ctx;
                });
                const origOffDrawImage = offCtxProto && typeof offCtxProto.drawImage === 'function'
                  ? offCtxProto.drawImage : null;
                const origOffPutImageData = offCtxProto && typeof offCtxProto.putImageData === 'function'
                  ? offCtxProto.putImageData : null;
                const origOffGetImageData = wrapMethod(offCtxProto, 'getImageData', function(orig, args) {
                  const img = orig.apply(this, args);
                  if (img && img.data && (img.width | 0) * (img.height | 0) >= 16) {
                    if (farblePixels(img.data, img.width, img.height)) reportFp('canvas');
                  }
                  return img;
                });
                wrapMethod(offProto, 'convertToBlob', function(orig, args) {
                  let w = 0, h = 0;
                  try { w = this.width | 0; h = this.height | 0; } catch (_) { return orig.apply(this, args); }
                  const pxCount = w * h;
                  if (w <= 0 || h <= 0 || pxCount < 16 || pxCount > MAX_FARBLE_PIXELS ||
                      !origOffGetContext || !origOffDrawImage || !origOffGetImageData || !origOffPutImageData) {
                    return orig.apply(this, args);
                  }
                  try {
                    const clone = new OrigOffscreenCanvas(w, h);
                    const ctx = createCloneContext2d(clone, origOffGetContext, offColorSpaces.get(this));
                    if (!ctx) return orig.apply(this, args);
                    origOffDrawImage.call(ctx, this, 0, 0);
                    const img = origOffGetImageData.call(ctx, 0, 0, w, h);
                    if (!farblePixels(img.data, w, h)) return orig.apply(this, args);
                    origOffPutImageData.call(ctx, img, 0, 0);
                    reportFp('canvas');
                    return orig.apply(clone, args);
                  } catch (_) {
                    return orig.apply(this, args);
                  }
                });
              }

              // --- 2. WebGL / WebGL2 Mitigation ---
              function wrapWebGL(proto) {
                if (!proto) return;
                wrapMethod(proto, 'getParameter', function(orig, args) {
                  const pname = args[0];
                  const val = orig.apply(this, args);
                  if (pname === 0x9245) {
                    if (val !== null && val !== undefined) {
                      reportFp('webgl');
                      return maskedVendor;
                    }
                    return val;
                  }
                  if (pname === 0x9246) {
                    if (val !== null && val !== undefined) {
                      reportFp('webgl');
                      return maskedRenderer;
                    }
                    return val;
                  }
                  if (fpLevel === 1 && val !== null && val !== undefined) {
                    if (typeof val === 'number') {
                      switch (pname) {
                        case 0x0D33: return Math.min(val, 16384);
                        case 0x851C: return Math.min(val, 8192);
                        case 0x84E8: return Math.min(val, 8192);
                        case 0x8872: return Math.min(val, 16);
                        case 0x8B4C: return Math.min(val, 16);
                        case 0x8B4D: return Math.min(val, 32);
                        case 0x8869: return Math.min(val, 16);
                        case 0x8DFC: return Math.min(val, 30);
                        case 0x8DFB: return Math.min(val, 1024);
                        case 0x8DFD: return Math.min(val, 1024);
                        case 0x8D57: return Math.min(val, 4);
                        default: break;
                      }
                    } else if (pname === 0x0D3A && typeof val.length === 'number' && val.length >= 2) {
                      val[0] = Math.min(val[0], 16384);
                      val[1] = Math.min(val[1], 16384);
                    }
                  }
                  return val;
                });

                wrapMethod(proto, 'getSupportedExtensions', function(orig, args) {
                  const exts = orig.apply(this, args);
                  if (!Array.isArray(exts) || exts.length <= 1) return exts;
                  const out = exts.slice();
                  const prng = mulberry32((siteSeed ^ 0x57474c45) >>> 0);
                  for (let i = out.length - 1; i > 0; i--) {
                    const j = Math.floor(prng() * (i + 1));
                    const tmp = out[i];
                    out[i] = out[j];
                    out[j] = tmp;
                  }
                  reportFp('webgl');
                  return out;
                });

                wrapMethod(proto, 'readPixels', function(orig, args) {
                  const res = orig.apply(this, args);
                  const width = args[2] | 0;
                  const height = args[3] | 0;
                  const pixels = args[6];
                  const dstOffset = args.length >= 8 ? (args[7] >>> 0) : 0;
                  const isByteView = pixels && ArrayBuffer.isView(pixels) && pixels.BYTES_PER_ELEMENT === 1;
                  if (isByteView && width > 0 && height > 0 &&
                      width * height >= 16 && dstOffset < pixels.length) {
                    const view = dstOffset > 0 ? pixels.subarray(dstOffset) : pixels;
                    if (view.length >= width * height * 4) {
                      if (farblePixels(view, width, height)) reportFp('webgl');
                    } else if (view.length >= 16) {
                      const prng = mulberry32(
                        (docSeed ^ Math.imul(width, 0x9e3779b1) ^ Math.imul(height, 0x85ebca6b)) >>> 0
                      );
                      const nudges = Math.min(8, Math.max(2, view.length >> 8));
                      for (let i = 0; i < nudges; i++) {
                        const idx = Math.floor(prng() * view.length);
                        const dir = prng() < 0.5 ? -1 : 1;
                        const v = view[idx];
                        view[idx] = (v + dir >= 0 && v + dir <= 255) ? (v + dir) : (v - dir);
                      }
                      reportFp('webgl');
                    }
                  }
                  return res;
                });
              }

              if (win.WebGLRenderingContext) wrapWebGL(win.WebGLRenderingContext.prototype);
              if (win.WebGL2RenderingContext) wrapWebGL(win.WebGL2RenderingContext.prototype);

              // --- 3. AudioContext Fingerprint Mitigation ---
              const farbledAudioBuffers = new WeakMap();
              const audioBufProto = win.AudioBuffer ? win.AudioBuffer.prototype : null;
              wrapMethod(audioBufProto, 'getChannelData', function(orig, args) {
                const buf = orig.apply(this, args);
                if (buf && buf.length >= 16) {
                  const ch = args[0] | 0;
)JS" + R"JS(                  let chSet = farbledAudioBuffers.get(this);
                  if ((!chSet || !chSet.has(ch)) && hasNonZeroSamples(buf)) {
                    const p = audioChannelParams(buf.length, ch);
                    for (let i = p.start; i < buf.length; i += p.stride) {
                      buf[i] += audioDeltaAt(p.channelSeed, i);
                    }
                    if (!chSet) {
                      chSet = new Set();
                      farbledAudioBuffers.set(this, chSet);
                    }
                    chSet.add(ch);
                    reportFp('audio');
                  }
                }
                return buf;
              });

              wrapMethod(audioBufProto, 'copyFromChannel', function(orig, args) {
                orig.apply(this, args);
                const dst = args[0];
                const ch = args[1] | 0;
                const bufferOffset = args.length >= 3 ? (args[2] >>> 0) : 0;
                const bufLen = this && typeof this.length === 'number' ? (this.length | 0) : 0;
                const isFloatView = dst && ArrayBuffer.isView(dst) && dst.BYTES_PER_ELEMENT === 4;
                if (isFloatView && dst.length > 0 && bufLen >= 16) {
                  const chSet = farbledAudioBuffers.get(this);
                  if ((!chSet || !chSet.has(ch)) && hasNonZeroSamples(dst)) {
                    const p = audioChannelParams(bufLen, ch);
                    const end = Math.min(bufLen, bufferOffset + dst.length);
                    if (end > bufferOffset) {
                      let first = p.start;
                      if (first < bufferOffset) {
                        const rem = (bufferOffset - first) % p.stride;
                        first = rem === 0 ? bufferOffset : (bufferOffset + p.stride - rem);
                      }
                      for (let i = first; i < end; i += p.stride) {
                        dst[i - bufferOffset] += audioDeltaAt(p.channelSeed, i);
                      }
                      reportFp('audio');
                    }
                  }
                }
              });

              const analyserProto = win.AnalyserNode ? win.AnalyserNode.prototype : null;
              wrapMethod(analyserProto, 'getFloatFrequencyData', function(orig, args) {
                orig.apply(this, args);
                const arr = args[0];
                if (arr && ArrayBuffer.isView(arr) && arr.BYTES_PER_ELEMENT === 4 && arr.length > 0) {
                  const prng = mulberry32((docSeed ^ Math.imul(arr.length, 0xc2b2ae35)) >>> 0);
                  const stride = Math.max(1, Math.min(8, arr.length >> 4));
                  const start = Math.floor(prng() * stride);
                  for (let i = start; i < arr.length; i += stride) {
                    if (Number.isFinite(arr[i])) arr[i] += (prng() - 0.5) * 2e-7;
                  }
                  reportFp('audio');
                }
              });

              wrapMethod(analyserProto, 'getByteFrequencyData', function(orig, args) {
                orig.apply(this, args);
                const arr = args[0];
                if (arr && ArrayBuffer.isView(arr) && arr.BYTES_PER_ELEMENT === 1 && arr.length > 0) {
                  const prng = mulberry32((docSeed ^ Math.imul(arr.length, 0x85ebca6b)) >>> 0);
                  const stride = Math.max(1, Math.min(8, arr.length >> 4));
                  const start = Math.floor(prng() * stride);
                  let touched = false;
                  for (let i = start; i < arr.length; i += stride) {
                    const v = arr[i];
                    if (v > 0) {
                      const dir = prng() < 0.5 ? -1 : 1;
                      arr[i] = (v + dir >= 0 && v + dir <= 255) ? (v + dir) : (v - dir);
                      touched = true;
                    }
                  }
                  if (touched) reportFp('audio');
                }
              });

              // --- 4. WebRTC MediaDevices Enumeration Scrubbing ---
              const mediaDevicesProto = win.MediaDevices ? win.MediaDevices.prototype : null;
              if (mediaDevicesProto) {
                wrapMethod(mediaDevicesProto, 'getUserMedia', function(orig, args) {
                  const constraints = args[0];
                  const promise = orig.apply(this, args);
                  if (promise && typeof promise.then === 'function') {
                    return promise.then(function(stream) {
                      try {
                        if (constraints && constraints.audio) mediaGrantState.audio = true;
                        if (constraints && constraints.video) mediaGrantState.video = true;
                        if (stream && typeof stream.getAudioTracks === 'function' && stream.getAudioTracks().length > 0)
                          mediaGrantState.audio = true;
                        if (stream && typeof stream.getVideoTracks === 'function' && stream.getVideoTracks().length > 0)
                          mediaGrantState.video = true;
                      } catch (_) {}
                      return stream;
                    });
                  }
                  return promise;
                });

                const mdiProto = win.MediaDeviceInfo ? win.MediaDeviceInfo.prototype : realmObject.prototype;
                function makeScrubbedDevice(kind) {
                  const dev = realmObject.create(mdiProto);
                  const defRO = function(k, v) {
                    realmObject.defineProperty(dev, k, {
                      value: v, writable: false, enumerable: true, configurable: true
                    });
                  };
                  defRO('deviceId', '');
                  defRO('groupId', '');
                  defRO('kind', kind);
                  defRO('label', '');
                  const toJsonFn = maskAsNative(({
                    toJSON() { return { deviceId: '', kind: kind, label: '', groupId: '' }; }
                  }).toJSON, 'toJSON', 0);
                  realmObject.defineProperty(dev, 'toJSON', {
                    value: toJsonFn, writable: true, enumerable: false, configurable: true
                  });
                  return dev;
                }

                wrapMethod(mediaDevicesProto, 'enumerateDevices', function(orig, args) {
                  const promise = orig.apply(this, args);
                  if (!promise || typeof promise.then !== 'function') return promise;
                  return promise.then(function(devices) {
                    if (!Array.isArray(devices)) return devices;
                    if (mediaGrantState.audio && mediaGrantState.video) return devices;
                    const out = [];
                    let sawAudioIn = false, sawVideoIn = false, scrubbed = false;
                    for (let i = 0; i < devices.length; i++) {
                      const d = devices[i];
                      if (!d) continue;
                      const kind = d.kind;
                      if (kind === 'audioinput') {
                        if (mediaGrantState.audio) out.push(d);
                        else {
                          if (d.label || d.deviceId || d.groupId || sawAudioIn) scrubbed = true;
                          if (!sawAudioIn) { sawAudioIn = true; out.push(makeScrubbedDevice('audioinput')); }
                        }
                      } else if (kind === 'videoinput') {
                        if (mediaGrantState.video) out.push(d);
                        else {
                          if (d.label || d.deviceId || d.groupId || sawVideoIn) scrubbed = true;
                          if (!sawVideoIn) { sawVideoIn = true; out.push(makeScrubbedDevice('videoinput')); }
                        }
                      } else if (kind === 'audiooutput') {
                        if (mediaGrantState.audio) out.push(d);
                        else scrubbed = true;
                      }
                    }
)JS" + R"JS(                    if (scrubbed) reportFp('mediaDevices');
                    return out;
                  });
                });
              }

              // --- 5. Hardware, Battery & Timing Hardening ---
              if (navProto) {
                if (typeof navProto.getBattery === 'function') {
                  const addL = maskAsNative(({ addEventListener() {} }).addEventListener, 'addEventListener', 2);
                  const remL = maskAsNative(({ removeEventListener() {} }).removeEventListener, 'removeEventListener', 2);
                  const dispE = maskAsNative(({ dispatchEvent() { return true; } }).dispatchEvent, 'dispatchEvent', 1);
                  wrapMethod(navProto, 'getBattery', function(orig, args) {
                    if (!this || (!(this instanceof navCtor) &&
                        realmObject.prototype.toString.call(this) !== '[object Navigator]')) {
                      return orig.apply(this, args);
                    }
                    reportFp('battery');
                    return Promise.resolve({
                      charging: true, chargingTime: 0, dischargingTime: Infinity, level: 1.0,
                      onchargingchange: null, onchargingtimechange: null,
                      ondischargingtimechange: null, onlevelchange: null,
                      addEventListener: addL, removeEventListener: remL, dispatchEvent: dispE
                    });
                  });
                }

                wrapGetter(navProto, 'hardwareConcurrency', function(origGet) {
                  const val = origGet.call(this);
                  reportFp('hardware');
                  const real = (typeof val === 'number' && val >= 2) ? val : 8;
                  const basePool = fpLevel === 1 ? [2, 4] : [2, 4, 6, 8];
                  const pool = basePool.filter(function(c) { return c <= Math.max(4, real); });
                  const choices = pool.length > 0 ? pool : [4];
                  const prng = mulberry32((siteSeed ^ 0x48574343) >>> 0);
                  return choices[Math.floor(prng() * choices.length)];
                });

                wrapGetter(navProto, 'deviceMemory', function(origGet) {
                  origGet.call(this);
                  reportFp('hardware');
                  return 8;
                });

                if (fpLevel === 1) {
                  const addConnL = maskAsNative(({ addEventListener() {} }).addEventListener, 'addEventListener', 2);
                  const remConnL = maskAsNative(({ removeEventListener() {} }).removeEventListener, 'removeEventListener', 2);
                  const dispConnE = maskAsNative(({ dispatchEvent() { return true; } }).dispatchEvent, 'dispatchEvent', 1);
                  const neutralConnection = {
                    effectiveType: '4g', rtt: 50, downlink: 10, saveData: false, onchange: null,
                    addEventListener: addConnL, removeEventListener: remConnL, dispatchEvent: dispConnE
                  };
                  wrapGetter(navProto, 'connection', function(origGet) {
                    origGet.call(this);
                    reportFp('hardware');
                    return neutralConnection;
                  });
                }
              }

              const perfProto = win.Performance ? win.Performance.prototype : null;
              if (perfProto) {
                const pDesc = realmObject.getOwnPropertyDescriptor(perfProto, 'now');
                if (pDesc && typeof pDesc.value === 'function') {
                  const origPerfNow = pDesc.value;
                  const wrappedPerfNow = ({
                    now() { return Math.round(origPerfNow.call(this) * 10) / 10; }
                  }).now;
                  maskAsNative(wrappedPerfNow, 'now', 0);
                  try {
                    realmObject.defineProperty(perfProto, 'now', {
                      value: wrappedPerfNow,
                      writable: pDesc.writable,
                      enumerable: pDesc.enumerable,
                      configurable: pDesc.configurable
                    });
                  } catch (_) {}
                }
              }
            }

            installIntoRealm(window);
            return installIntoRealm;
          })
        )JS";

        const std::string cacheKey = siteKey + "|" + navNonce + "|" +
                                     (applyGpc ? "1" : "0") + "|" +
                                     (applyFp ? "1" : "0") + "|" +
                                     std::to_string(cfg.level) + "|" +
                                     (mediaAllowedAudio ? "1" : "0") + "|" +
                                     (mediaAllowedVideo ? "1" : "0");

        if (!frame->IsMain() && (frameHost.empty() || frameHost == topHost)) {
            auto cit = privacyRealmCaches_.find(bid);
            if (cit != privacyRealmCaches_.end() &&
                cit->second.key == cacheKey &&
                cit->second.mainContext &&
                cit->second.mainContext->IsValid() &&
                cit->second.installIntoRealmFn &&
                cit->second.installIntoRealmFn->IsFunction()) {
                CefRefPtr<CefV8Value> subGlobal;
                if (context->Enter()) {
                    subGlobal = context->GetGlobal();
                    context->Exit();
                }
                if (subGlobal && cit->second.mainContext->Enter()) {
                    CefV8ValueList callArgs;
                    callArgs.push_back(subGlobal);
                    cit->second.installIntoRealmFn->ExecuteFunction(nullptr, callArgs);
                    const bool ok = !cit->second.installIntoRealmFn->HasException();
                    if (!ok) cit->second.installIntoRealmFn->ClearException();
                    cit->second.mainContext->Exit();
                    if (ok) return;
                }
            }
        }

        if (context->Enter()) {
            CefRefPtr<CefV8Value> privacyInstaller;
            CefRefPtr<CefV8Exception> privacyEx;
            if (context->Eval(kPrivacyJS, CefString(), 0, privacyInstaller, privacyEx) &&
                privacyInstaller && privacyInstaller->IsFunction()) {
                CefRefPtr<CefV8Handler> handler = new SafariumRenderV8Handler(frame);
                CefV8ValueList args;
                args.push_back(CefV8Value::CreateBool(applyGpc));
                args.push_back(CefV8Value::CreateBool(applyFp));
                args.push_back(CefV8Value::CreateInt(cfg.level));
                args.push_back(CefV8Value::CreateString(siteSeedStr));
                args.push_back(CefV8Value::CreateString(docSeedStr));
                args.push_back(CefV8Value::CreateString(topHost));
                args.push_back(CefV8Value::CreateString(frameHost));
                args.push_back(CefV8Value::CreateBool(mediaAllowedAudio));
                args.push_back(CefV8Value::CreateBool(mediaAllowedVideo));
                args.push_back(CefV8Value::CreateString(kMaskedWebGLVendor));
                args.push_back(CefV8Value::CreateString(kMaskedWebGLRenderer));
                args.push_back(CefV8Value::CreateFunction("reportPrivacyFpEvent", handler));
                CefRefPtr<CefV8Value> installIntoRealmFn = privacyInstaller->ExecuteFunction(nullptr, args);
                if (frame->IsMain() && installIntoRealmFn && installIntoRealmFn->IsFunction()) {
                    privacyRealmCaches_[bid] = PrivacyRealmCache{context, installIntoRealmFn, cacheKey};
                }
            }
            context->Exit();
        }
    }

    struct ScrollHooks {
        CefRefPtr<CefV8Context> context;
        CefRefPtr<CefV8Value> probe;
        CefRefPtr<CefV8Value> scrollTo;
    };
    std::unordered_map<std::string, ScrollHooks> scrollHooks_;
    std::unordered_map<int, bool> deferMediaByBrowser_;
    std::unordered_map<int, bool> offscreenShellByBrowser_;
    std::unordered_set<int> extensionPopupBrowsers_;
    std::unordered_map<int, RenderPrivacyConfig> privacyConfigs_;
    std::unordered_map<int, std::string> mainFrameNavNonces_;
    std::unordered_map<int, PrivacyRealmCache> privacyRealmCaches_;
    IMPLEMENT_REFCOUNTING(SafariumRenderApp);
};
} // namespace

void initRenderPrivacyFromCommandLine(CefRefPtr<CefCommandLine> commandLine) {
    if (!commandLine) return;
    auto& cfg = launchPrivacyConfig();
    if (commandLine->HasSwitch("sx-privacy-fp"))
        cfg.fpEnabled = (commandLine->GetSwitchValue("sx-privacy-fp").ToString() != "0");
    if (commandLine->HasSwitch("sx-privacy-scope"))
        cfg.fpScope = std::atoi(commandLine->GetSwitchValue("sx-privacy-scope").ToString().c_str());
    if (commandLine->HasSwitch("sx-privacy-gpc"))
        cfg.gpcEnabled = (commandLine->GetSwitchValue("sx-privacy-gpc").ToString() == "1");
    if (commandLine->HasSwitch("sx-privacy-level"))
        cfg.level = std::atoi(commandLine->GetSwitchValue("sx-privacy-level").ToString().c_str());
    if (commandLine->HasSwitch("sx-privacy-cb-default"))
        cfg.cbDefault = std::atoi(commandLine->GetSwitchValue("sx-privacy-cb-default").ToString().c_str());
    if (commandLine->HasSwitch("sx-privacy-mic-default"))
        cfg.micDefault = std::atoi(commandLine->GetSwitchValue("sx-privacy-mic-default").ToString().c_str());
    if (commandLine->HasSwitch("sx-privacy-cam-default"))
        cfg.camDefault = std::atoi(commandLine->GetSwitchValue("sx-privacy-cam-default").ToString().c_str());
    if (commandLine->HasSwitch("sx-privacy-salt"))
        cfg.sessionSalt = commandLine->GetSwitchValue("sx-privacy-salt").ToString();
    if (commandLine->HasSwitch("sx-privacy-disabled-hosts"))
        parseCommaHosts(commandLine->GetSwitchValue("sx-privacy-disabled-hosts").ToString(), cfg.disabledHosts);
    if (commandLine->HasSwitch("sx-privacy-enabled-hosts"))
        parseCommaHosts(commandLine->GetSwitchValue("sx-privacy-enabled-hosts").ToString(), cfg.enabledHosts);
    if (commandLine->HasSwitch("sx-privacy-mic-allowed-hosts"))
        parseCommaHosts(commandLine->GetSwitchValue("sx-privacy-mic-allowed-hosts").ToString(), cfg.micAllowedHosts);
    if (commandLine->HasSwitch("sx-privacy-cam-allowed-hosts"))
        parseCommaHosts(commandLine->GetSwitchValue("sx-privacy-cam-allowed-hosts").ToString(), cfg.camAllowedHosts);
    if (cfg.sessionSalt.empty())
        cfg.sessionSalt = defaultSessionSalt();
}

CefRefPtr<CefApp> makeCefRenderApp() {
    return new SafariumRenderApp();
}

} // namespace safarium
