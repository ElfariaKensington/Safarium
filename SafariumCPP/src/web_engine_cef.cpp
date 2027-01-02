#include "web_engine.hpp"
#include "youtube_theater.hpp"
#include "described_extension.hpp"
#include "pip_page_script.hpp"
#include "tab_drop_window.hpp"
#include "mock_browser.hpp"
#include "site_storage.hpp"
#include "profile_context_cef.hpp"
#include "profile_store.hpp"
#include "app_link.hpp"
#include "SXDevToolsTheme.h"
#include "SXExtensionDetails.hpp"
#include "devtools_window.hpp"
#include "SXPrivacyEngine.h"
#include "browser_settings.hpp"
#include "browser_ui_fonts.hpp"
#include "json_lite.hpp"
#include "safarium_web_fonts.hpp"
#include "tab_thumbnail_cache.hpp"
#if defined(__APPLE__)
#include <dispatch/dispatch.h>
#include "cef_surface_mac.hpp"
#include "external_open_mac.hpp"
#include "extension_runtime_mac.hpp"
#include "include/cef_client.h"
namespace safarium::extensions { CefRefPtr<CefClient> makeWindowClient(); }
#endif
#if !defined(__APPLE__)
#include "cef_render_process.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <deque>
#include <mutex>
#include <tuple>
#include <utility>
#include <thread>
#include <set>
#include <unordered_set>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <commctrl.h>
#pragma comment(lib, "comctl32.lib")
#endif

#include "include/cef_app.h"
#include "include/cef_parser.h"
#include "include/base/cef_logging.h"
#include "include/cef_task.h"
#include "include/cef_request_context_handler.h"
#include "include/cef_browser.h"
#include "include/cef_client.h"
#include "include/cef_command_handler.h"
#include "include/cef_id_mappers.h"
#include "include/cef_context_menu_handler.h"
#include "include/cef_input_handler.h"
#include "include/cef_keyboard_handler.h"
#include "include/cef_input_event_utils.h"
#include "include/cef_dialog_handler.h"
#include "include/cef_devtools_message_observer.h"
#include "include/cef_display_handler.h"
#include "include/cef_download_handler.h"
#include "include/cef_drag_data.h"
#include "include/cef_image.h"
#include "include/cef_jsdialog_handler.h"
#include "include/cef_keyboard_handler.h"
#include "include/cef_permission_handler.h"
#include "include/cef_find_handler.h"
#include "include/cef_life_span_handler.h"
#include "include/cef_load_handler.h"
#include "include/cef_render_handler.h"
#include "include/cef_cookie.h"
#include "include/cef_request_handler.h"
#include "include/cef_resource_handler.h"
#include "include/cef_resource_request_handler.h"
#include "include/cef_ssl_info.h"
#ifdef __APPLE__
#include "include/wrapper/cef_library_loader.h"
#include <CoreFoundation/CoreFoundation.h>
#include <mach-o/dyld.h>
#endif

namespace safarium {
#ifdef __APPLE__
void installCefApplicationProtocolHooks();
bool transcodeMacImageFileToPNG(const std::string& path, std::vector<uint8_t>& outPng);
#endif

namespace {

// Include pending CreateBrowser and ShowDevTools requests. Waiting only for
// browsers already delivered to OnAfterCreated can race a close at startup.
std::atomic<int> outstandingBrowsers{0};
std::atomic<bool> immediatePumpPending{false};
#ifdef __APPLE__
std::atomic<bool> macPumpActive{false};
std::atomic<bool> macImmediateBlockScheduled{false};
std::mutex macTimerMutex;
CFRunLoopTimerRef macPumpTimer = nullptr;
CFAbsoluteTime macTimerFireDate = 0.0;

void cancelMacPumpTimer() {
    std::lock_guard<std::mutex> lk(macTimerMutex);
    if (macPumpTimer) {
        CFRunLoopTimerInvalidate(macPumpTimer);
        CFRelease(macPumpTimer);
        macPumpTimer = nullptr;
    }
    macTimerFireDate = 0.0;
}

void scheduleMacMessagePumpWork(int64_t delayMs) {
    if (!macPumpActive.load(std::memory_order_acquire)) return;
    if (delayMs <= 0) {
        immediatePumpPending.store(true, std::memory_order_release);
        if (!macImmediateBlockScheduled.exchange(true, std::memory_order_acq_rel)) {
            if (CFRunLoopRef mainLoop = CFRunLoopGetMain()) {
                CFRunLoopPerformBlock(mainLoop, kCFRunLoopCommonModes, ^{
                    macImmediateBlockScheduled.store(false, std::memory_order_release);
                    if (macPumpActive.load(std::memory_order_acquire)) {
                        WebEngine::shared().pumpMessageLoop();
                    }
                });
                CFRunLoopWakeUp(mainLoop);
            } else {
                macImmediateBlockScheduled.store(false, std::memory_order_release);
            }
        }
        return;
    }
    if (immediatePumpPending.load(std::memory_order_acquire) ||
        macImmediateBlockScheduled.load(std::memory_order_acquire)) {
        return;
    }
    const double sec = std::clamp(static_cast<double>(delayMs) / 1000.0, 0.001, 10.0);
    const CFAbsoluteTime due = CFAbsoluteTimeGetCurrent() + sec;
    std::lock_guard<std::mutex> lk(macTimerMutex);
    if (macPumpTimer && CFRunLoopTimerIsValid(macPumpTimer) &&
        macTimerFireDate > 0.0 && macTimerFireDate <= due + 0.002) {
        return;
    }
    if (macPumpTimer) {
        CFRunLoopTimerInvalidate(macPumpTimer);
        CFRelease(macPumpTimer);
        macPumpTimer = nullptr;
    }
    macPumpTimer = CFRunLoopTimerCreateWithHandler(
        kCFAllocatorDefault, due, 0.0, 0, 0, ^(CFRunLoopTimerRef timer) {
            {
                std::lock_guard<std::mutex> tlk(macTimerMutex);
                if (macPumpTimer == timer) {
                    CFRelease(macPumpTimer);
                    macPumpTimer = nullptr;
                    macTimerFireDate = 0.0;
                }
            }
            if (macPumpActive.load(std::memory_order_acquire)) {
                WebEngine::shared().pumpMessageLoop();
            }
        });
    if (macPumpTimer) {
        CFRunLoopTimerSetTolerance(macPumpTimer, sec <= 0.020 ? 0.0 : std::min(1.0, sec * 0.25));
        macTimerFireDate = due;
        if (CFRunLoopRef mainLoop = CFRunLoopGetMain()) {
            CFRunLoopAddTimer(mainLoop, macPumpTimer, kCFRunLoopCommonModes);
            CFRunLoopWakeUp(mainLoop);
        }
    }
}
#endif
#ifdef _WIN32
std::atomic<DWORD> messagePumpThread{0};

// The browser process must never present Chromium's own top-level shell.
// CEF can create new Chrome-style windows outside the client callbacks, so
// enforce this at the native window boundary before any window becomes visible.
HHOOK chromeWindowHook = nullptr;
HHOOK chromeWindowMessageHook = nullptr;

bool isChromiumWidget(HWND window) {
    wchar_t name[64]{};
    return GetClassNameW(window, name, std::size(name)) &&
        std::wstring_view(name).starts_with(L"Chrome_WidgetWin_");
}

bool isUnapprovedChromeWindow(HWND window) {
    return isChromiumWidget(window) &&
        !(GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD);
}

LRESULT CALLBACK chromeWindowProcedure(HWND window, UINT message, WPARAM wparam,
                                         LPARAM lparam, UINT_PTR id, DWORD_PTR) {
    if (isUnapprovedChromeWindow(window)) {
        if (message == WM_WINDOWPOSCHANGING) {
            auto* position = reinterpret_cast<WINDOWPOS*>(lparam);
            if (position->flags & SWP_SHOWWINDOW) {
                position->flags = (position->flags & ~SWP_SHOWWINDOW) | SWP_HIDEWINDOW | SWP_NOACTIVATE;
            }
        } else if (message == WM_STYLECHANGING && wparam == GWL_STYLE) {
            auto* style = reinterpret_cast<STYLESTRUCT*>(lparam);
            if (!(style->styleNew & WS_CHILD)) style->styleNew &= ~WS_VISIBLE;
        }
    }
    if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(window, chromeWindowProcedure, id);
    }
    const auto result = DefSubclassProc(window, message, wparam, lparam);
    if (message == WM_WINDOWPOSCHANGED && isUnapprovedChromeWindow(window) &&
        IsWindowVisible(window)) {
        SetWindowPos(window, nullptr, 0, 0, 0, 0,
                     SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    return result;
}

LRESULT CALLBACK chromeWindowCreationHook(int code, WPARAM wparam, LPARAM lparam) {
    auto window = reinterpret_cast<HWND>(wparam);
    if (code == HCBT_CREATEWND) {
        auto* creation = reinterpret_cast<CBT_CREATEWNDW*>(lparam);
        const auto* name = creation->lpcs->lpszClass;
        const bool chrome = isChromiumWidget(window) ||
            (name && !IS_INTRESOURCE(name) && std::wstring_view(name).starts_with(L"Chrome_WidgetWin_"));
        if (chrome) {
            if (!(creation->lpcs->style & WS_CHILD)) creation->lpcs->style &= ~WS_VISIBLE;
            // Install even on children: Chromium can reparent a widget later.
            if (!SetWindowSubclass(window, chromeWindowProcedure, 1, 0)) return 1;
        }
    } else if (code == HCBT_ACTIVATE && isUnapprovedChromeWindow(window)) {
        return 1;
    }
    return CallNextHookEx(chromeWindowHook, code, wparam, lparam);
}

LRESULT CALLBACK chromeWindowMessages(int code, WPARAM wparam, LPARAM lparam) {
    if (code >= 0) {
        const auto* message = reinterpret_cast<CWPSTRUCT*>(lparam);
        if ((message->message == WM_NCCREATE || message->message == WM_CREATE) &&
            isChromiumWidget(message->hwnd)) {
            // Some registered classes are represented by an atom during CBT
            // creation. Ensure the real widget procedure is guarded as well.
            if (!SetWindowSubclass(message->hwnd, chromeWindowProcedure, 1, 0))
                std::exit(EXIT_FAILURE);
        }
    }
    return CallNextHookEx(chromeWindowMessageHook, code, wparam, lparam);
}
#endif

std::string installPageFont(std::string_view family, std::span<const unsigned char> data,
                            std::string_view weights) {
    return "if(!Array.from(document.fonts).some(f=>f.family==='" + std::string(family) +
           "')) document.fonts.add(new FontFace('" + std::string(family) +
           "', Uint8Array.from(atob('" + CefBase64Encode(data.data(), data.size()).ToString() +
           "'), c=>c.charCodeAt(0)), {weight:'" + std::string(weights) + "'}));";
}

// These Chrome-runtime surfaces are host-owned tools. Commands that
// belong to Chrome's browser UI must never create a browser window.
class ChromeToolClient : public CefClient,
                         public CefCommandHandler,
                         public CefInputHandler,
                         public CefKeyboardHandler {
public:
    CefRefPtr<CefCommandHandler> GetCommandHandler() override { return this; }
    CefRefPtr<CefInputHandler> GetInputHandler() override { return this; }
    bool OnKeyboardEvent(CefRefPtr<CefBrowser>,
                         const CefKeyboardInputEvent& event,
                         const CefInputEventContext&) override {
#if defined(__APPLE__)
        if ((event.modifiers & CEF_EVENTFLAG_COMMAND_DOWN) == 0) return true;
#else
        (void)event;
#endif
        return false;
    }
    bool OnKeyEvent(CefRefPtr<CefBrowser>, const CefKeyEvent& event, CefEventHandle) override {
#if defined(__APPLE__)
        if ((event.modifiers & EVENTFLAG_COMMAND_DOWN) == 0) return true;
#else
        (void)event;
#endif
        return false;
    }
    bool OnChromeCommand(CefRefPtr<CefBrowser>, int command, cef_window_open_disposition_t) override {
        // Keep editing, zoom and closing the tool available.
        static const int allowed[] = {
            cef_id_for_command_id_name("IDC_CUT"),
            cef_id_for_command_id_name("IDC_COPY"),
            cef_id_for_command_id_name("IDC_PASTE"),
            cef_id_for_command_id_name("IDC_ZOOM_PLUS"),
            cef_id_for_command_id_name("IDC_ZOOM_NORMAL"),
            cef_id_for_command_id_name("IDC_ZOOM_MINUS"),
            cef_id_for_command_id_name("IDC_CLOSE_WINDOW"),
            cef_id_for_command_id_name("IDC_CLOSE_TAB")
        };
        return std::find(std::begin(allowed), std::end(allowed), command) == std::end(allowed);
    }
    bool IsChromeAppMenuItemVisible(CefRefPtr<CefBrowser>, int) override { return false; }
    bool IsChromeToolbarButtonVisible(cef_chrome_toolbar_button_type_t) override { return false; }
    bool IsChromePageActionIconVisible(cef_chrome_page_action_icon_type_t) override { return false; }
};

#ifndef __APPLE__
// A browser created without a Safarium-owned client is never a valid UI.
class UnexpectedChromeClient final : public ChromeToolClient, public CefLifeSpanHandler {
public:
    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
        ++outstandingBrowsers;
#ifdef _WIN32
        if (auto window = browser->GetHost()->GetWindowHandle())
            ShowWindow(GetAncestor(window, GA_ROOT), SW_HIDE);
#endif
        browser->GetHost()->CloseBrowser(true);
    }
    void OnBeforeClose(CefRefPtr<CefBrowser>) override { --outstandingBrowsers; }
    bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int,
                       const CefString&, const CefString&, WindowOpenDisposition,
                       bool, const CefPopupFeatures&, CefWindowInfo&, CefRefPtr<CefClient>&,
                       CefBrowserSettings&, CefRefPtr<CefDictionaryValue>&, bool*) override { return true; }
    IMPLEMENT_REFCOUNTING(UnexpectedChromeClient);
};

// Chromium's extension manager is a Chrome-runtime WebUI, as used by
// SXLiveExtensionLoader in BrowserCore. Only host-requested operations reach it.
class ExtensionAdminClient final : public ChromeToolClient, public CefDialogHandler,
                                    public CefDisplayHandler, public CefLoadHandler,
                                    public CefLifeSpanHandler {
public:
    enum class Operation { Load, Enable, PrivateAccess, Uninstall, Details };
    using Clock = std::chrono::steady_clock;
    struct Task {
        int request;
        Operation operation;
        std::string argument;
        bool value;
        WebEngine::ExtensionCompletion done;
        Clock::time_point deadline;
    };

    CefRefPtr<CefDialogHandler> GetDialogHandler() override { return this; }
    CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
    CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }

    void enqueue(Operation operation, std::string argument, bool value, WebEngine::ExtensionCompletion done) {
        if (shuttingDown_) { if (done) done(false, "Extension manager is closing."); return; }
        queue_.push_back({++nextRequest_, operation, std::move(argument), value, std::move(done), Clock::now() + std::chrono::seconds(15)});
        advance();
    }

    void advance() {
        if (shuttingDown_) return;
        auto now = Clock::now();
        if (active_ && now >= active_->deadline) {
            closeBrowser();
            complete(false, "Extension operation timed out.");
        }
        while (!queue_.empty() && now >= queue_.front().deadline) {
            auto expired = std::move(queue_.front().done); queue_.pop_front();
            if (expired) expired(false, "Extension manager did not become ready.");
        }
        if (queue_.empty()) {
            if (browser_ && !active_ && now - idleSince_ >= std::chrono::seconds(2)) closeBrowser();
            return;
        }
        if (!browser_ && !creating_) createBrowser();
        if (!browser_ || !ready_ || closing_ || active_) return;
        active_ = std::move(queue_.front()); queue_.pop_front();
        active_->deadline = now + std::chrono::seconds(8);
        runActive();
    }

    void shutdown() {
        shuttingDown_ = true;
        if (active_) complete(false, "Extension manager is closing.");
        while (!queue_.empty()) {
            auto done = std::move(queue_.front().done); queue_.pop_front();
            if (done) done(false, "Extension manager is closing.");
        }
        closeBrowser();
    }

    bool OnFileDialog(CefRefPtr<CefBrowser> browser, FileDialogMode, const CefString&,
                      const CefString&, const std::vector<CefString>&, const std::vector<CefString>&,
                      const std::vector<CefString>&, CefRefPtr<CefFileDialogCallback> callback) override {
        if (!callback) return true;
        if (browser_ && browser->IsSame(browser_) && active_ && active_->operation == Operation::Load &&
            !pendingFolder_.empty()) {
            std::vector<CefString> paths{CefString(pendingFolder_)};
            pendingFolder_.clear();
            callback->Continue(paths);
        } else callback->Cancel();
        return true;
    }

    bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int,
                       const CefString&, const CefString&, WindowOpenDisposition,
                       bool, const CefPopupFeatures&, CefWindowInfo&, CefRefPtr<CefClient>&,
                       CefBrowserSettings&, CefRefPtr<CefDictionaryValue>&, bool*) override { return true; }

    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
        if (!browser) return;
        if (creating_ && !browser_) {
            creating_ = false;
            browser_ = browser;
            if (shuttingDown_ || queue_.empty()) closeBrowser();
            return;
        }
        ++outstandingBrowsers;
        browser->GetHost()->CloseBrowser(true);
    }

    void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
        --outstandingBrowsers;
        if (!browser_ || !browser->IsSame(browser_)) return;
        browser_ = nullptr;
        ready_ = closing_ = false;
        if (!shuttingDown_ && active_ && selfUninstallReq_ == active_->request) {
            selfUninstallReq_ = 0;
            const auto removedId = active_->argument;
            complete(true, removedId);
            advance();
            return;
        }
        if (active_) complete(false, "Extension manager closed unexpectedly.");
    }

    void OnLoadError(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                     ErrorCode errorCode, const CefString&, const CefString&) override {
        if (browser_ && browser->IsSame(browser_) && frame && frame->IsMain() &&
            active_ && selfUninstallReq_ == active_->request && errorCode != ERR_ABORTED) {
            frame->LoadURL("chrome://extensions/");
        }
    }

    void OnLoadEnd(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int) override {
        if (!browser_ || !browser->IsSame(browser_) || !frame || !frame->IsMain()) return;
        const auto url = frame->GetURL().ToString();
        if (active_ && selfUninstallReq_ == active_->request &&
            url == ("chrome-extension://" + active_->argument + "/manifest.json")) {
            const int req = active_->request;
            frame->ExecuteJavaScript(
                "try { chrome.management.uninstallSelf({showConfirmDialog:false}); } catch (_) {}",
                frame->GetURL(), 0);
            CefRefPtr<ExtensionAdminClient> self(this);
            class DelayedReloadTask final : public CefTask {
                CefRefPtr<ExtensionAdminClient> self_;
                int req_;
            public:
                DelayedReloadTask(CefRefPtr<ExtensionAdminClient> self, int req)
                    : self_(std::move(self)), req_(req) {}
                void Execute() override {
                    if (self_->active_ && self_->active_->request == req_ && self_->selfUninstallReq_ == req_ &&
                        self_->browser_ && self_->browser_->GetMainFrame())
                        self_->browser_->GetMainFrame()->LoadURL("chrome://extensions/");
                }
                IMPLEMENT_REFCOUNTING(DelayedReloadTask);
            };
            CefPostDelayedTask(TID_UI, new DelayedReloadTask(self, req), 45);
            return;
        }
        if (!url.starts_with("chrome://extensions/")) return;
        ready_ = true;
        if (active_ && selfUninstallReq_ == active_->request) {
            selfUninstallReq_ = 0;
            complete(true, active_->argument);
        }
        advance();
    }

    bool OnConsoleMessage(CefRefPtr<CefBrowser> browser, cef_log_severity_t, const CefString& message,
                          const CefString&, int) override {
        if (!browser_ || !browser->IsSame(browser_) || !active_ || !browser_->GetMainFrame() ||
            !browser_->GetMainFrame()->GetURL().ToString().starts_with("chrome://extensions/")) return false;
        const std::string selfNavPrefix = "__SX_SELF_UNINSTALL_NAV__:";
        auto rawText = message.ToString();
        if (rawText.starts_with(selfNavPrefix)) {
            int req = std::atoi(rawText.substr(selfNavPrefix.size()).c_str());
            if (req == active_->request) {
                ready_ = false;
                selfUninstallReq_ = req;
                browser_->GetMainFrame()->LoadURL("chrome-extension://" + active_->argument + "/manifest.json");
            }
            return true;
        }
        const std::string prefix = "__SX_LIVE_EXT__:";
        auto text = message.ToString();
        if (!text.starts_with(prefix)) return false;
        Json result;
        if (!Json::parse(text.substr(prefix.size()), result) || result.get("reqId").asInt() != active_->request) return true;
        if (!result.get("ok").asBool()) {
            const auto& error = result.get("err");
            auto description = error.isString() ? error.sval : error.get("error").sval;
            complete(false, description.empty() ? "Chromium could not complete the extension operation." : description);
        } else if (active_->operation == Operation::Load) {
            std::string matched;
            bool enabled = false;
            const auto target = comparablePath(active_->argument);
            for (const auto& item : result.get("items").aval) {
                auto id = item.get("id").sval;
                if (!target.empty() && comparablePath(item.get("path").sval) == target &&
                    validID(id)) { matched = std::move(id); enabled = item.get("state").sval == "ENABLED"; break; }
            }
            if (!matched.empty() && !enabled) {
                // Source BrowserCore enables the matching package again after a reload.
                active_->operation = Operation::Enable;
                active_->argument = std::move(matched);
                active_->value = true;
                pendingFolder_.clear();
                runActive();
                return true;
            }
            const bool success = !matched.empty();
            complete(success, success ? std::move(matched) : "Chromium did not report the selected extension as enabled.");
        } else if (active_->operation == Operation::Details) complete(true, text.substr(prefix.size()));
        else complete(true, active_->argument);
        return true;
    }

    static bool validID(const std::string& id) {
        return id.size() == 32 && std::all_of(id.begin(), id.end(), [](char c) { return c >= 'a' && c <= 'p'; });
    }

private:
    CefRefPtr<CefBrowser> browser_;
    std::deque<Task> queue_;
    std::optional<Task> active_;
    std::string pendingFolder_;
    int nextRequest_ = 0;
    int selfUninstallReq_ = 0;
    bool ready_ = false, creating_ = false, closing_ = false, shuttingDown_ = false;
    Clock::time_point idleSince_ = Clock::now();

    static std::string comparablePath(const std::string& raw) {
        if (raw.empty()) return {};
        std::error_code ec;
        auto path = std::filesystem::weakly_canonical(std::filesystem::path(std::u8string(raw.begin(), raw.end())), ec);
        if (ec) return {};
        auto utf = path.generic_u8string();
        std::string result(utf.begin(), utf.end());
#ifdef _WIN32
        std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) { return char(std::tolower(c)); });
#endif
        return result;
    }

    void createBrowser() {
        if (auto ctx = CefRequestContext::GetGlobalContext()) {
            auto value = CefValue::Create(); value->SetBool(true);
            CefString error;
            ctx->SetPreference("extensions.ui.developer_mode", value, error);
        }
        CefWindowInfo window;
#if defined(_WIN32)
        window.SetAsPopup(nullptr, "Safarium Extensions");
        window.style &= ~WS_VISIBLE;
#elif defined(__APPLE__)
        window.hidden = true;
#endif
        window.bounds = CefRect(-30000, -30000, 100, 100);
        window.runtime_style = CEF_RUNTIME_STYLE_CHROME;
        CefBrowserSettings settings;
        creating_ = true;
        ++outstandingBrowsers;
        if (!CefBrowserHost::CreateBrowser(window, this, "chrome://extensions/", settings, nullptr, nullptr)) {
            --outstandingBrowsers;
            creating_ = false;
            auto done = std::move(queue_.front().done); queue_.pop_front();
            if (done) done(false, "Could not open Chromium extension manager.");
        }
    }

    void closeBrowser() {
        if (browser_ && !closing_) { closing_ = true; browser_->GetHost()->CloseBrowser(true); }
    }

    void complete(bool success, std::string detail) {
        if (!active_) return;
        auto done = std::move(active_->done);
        active_.reset();
        pendingFolder_.clear();
        idleSince_ = Clock::now();
        if (done) done(success, std::move(detail));
    }

    void runActive() {
        auto& task = *active_;
        std::string body;
        if (task.operation == Operation::Load) {
            pendingFolder_ = task.argument;
            // The folder was selected by the host's import consent flow.
            body = "try { await chrome.developerPrivate.updateProfileConfiguration({inDeveloperMode:true}); } catch (_) {}"
                   "const err=await chrome.developerPrivate.loadUnpacked({failQuietly:true,populateError:true});"
                   "const list=await chrome.developerPrivate.getExtensionsInfo({includeDisabled:true});"
                   "report({ok:!err,err:err||null,items:(list||[]).map(x=>({id:x.id,path:x.path,state:x.state}))});";
        } else if (task.operation == Operation::Details) {
            body = std::string("const details=await (") + kSXExtensionDetails + ")(" + task.argument + ");report({ok:true,...details});";
        } else {
            const auto id = Json::escape(task.argument, true);
            const std::string value = task.value ? "true" : "false";
            if (task.operation == Operation::Enable) body = "await chrome.management.setEnabled(" + id + "," + value + ");";
            else if (task.operation == Operation::PrivateAccess)
                body = "await chrome.developerPrivate.updateExtensionConfiguration({extensionId:" + id + ",incognitoAccess:" + value + "});";
            else {
                body = "const list=await chrome.developerPrivate.getExtensionsInfo({includeDisabled:true});"
                       "const item=(list||[]).find(x=>x.id===" + id + ");"
                       "if(!item){report({ok:true});return;}"
                       "if(item.state!=='ENABLED'){try{await chrome.management.setEnabled(" + id + ",true);}catch(_){}}"
                       "console.log('__SX_SELF_UNINSTALL_NAV__:" + std::to_string(task.request) + "');return;";
            }
            body += "report({ok:true});";
        }
        auto js = "(async()=>{const report=(result)=>console.log('__SX_LIVE_EXT__:'+JSON.stringify({reqId:" +
            std::to_string(task.request) + ",...result}));try{" + body + "}catch(e){report({ok:false,err:String(e)});}})();";
        browser_->GetMainFrame()->ExecuteJavaScript(js, "chrome://extensions/", 0);
    }
    IMPLEMENT_REFCOUNTING(ExtensionAdminClient);
};

CefRefPtr<ExtensionAdminClient> extensionAdmin;

#endif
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

// Disk-backed request contexts may finish opening after CreateContext returns.
// CEF accepts CreateBrowser immediately, but SetPreference requires this callback.
class ContextPreferences final : public CefRequestContextHandler {
public:
    ContextPreferences(const BrowserSettingsData& settings, bool isPrivate)
        : pending(settings), privateMode(isPrivate) {}
    void OnRequestContextInitialized(CefRefPtr<CefRequestContext> context) override;
    std::optional<BrowserSettingsData> pending;
    const bool privateMode;
    IMPLEMENT_REFCOUNTING(ContextPreferences);
};

struct BrowserContext {
    CefRefPtr<CefRequestContext> context;
    CefRefPtr<ContextPreferences> preferences;

    void create(const CefRequestContextSettings& options, const BrowserSettingsData& settings, bool isPrivate) {
        preferences = new ContextPreferences(settings, isPrivate);
        context = CefRequestContext::CreateContext(options, preferences);
    }
    CefRefPtr<CefRequestContext> readyForUpdate(const BrowserSettingsData& settings) const {
        if (preferences && preferences->pending) {
            preferences->pending = settings;
            return nullptr;
        }
        return context;
    }
};

struct EnginePrivacyConfig {
    std::mutex mu;
    PrivacyEngine* privacy = nullptr;
    std::string downloadsDir;
    std::filesystem::path rootCachePath;
    BrowserSettingsData settings;
    BrowserContext privateContext;
    std::unordered_map<std::string, BrowserContext> profileContexts;
    std::set<std::string> retiredProfiles;
};

EnginePrivacyConfig& engineConfig() {
    static EnginePrivacyConfig cfg;
    return cfg;
}

class SafariumCefClient;

namespace {
using PermissionKey = std::tuple<bool, bool, std::string, uint32_t>;
std::map<PermissionKey, bool> sessionPermissions;
std::mutex liveClientsMutex;
std::unordered_set<SafariumCefClient*> liveClients;

sx::privacy::PolicySnapshot buildPolicySnapshot(const BrowserSettingsData& s) {
    sx::privacy::PolicySnapshot snap;
    snap.prevent_cross_site_tracking = s.preventCrossSiteTracking;
    snap.block_all_cookies = s.blockAllCookies;
    snap.advanced_fingerprint = s.advancedFingerprint;
    snap.advanced_fingerprint_scope = s.advancedFingerprintScope;
    snap.global_privacy_control = s.globalPrivacyControl;
    snap.https_only_mode = s.upgradeToHTTPS;
    snap.warn_http = s.warnHTTP;
    snap.strip_tracking_params = s.stripTrackingParameters;
    snap.referrer_trimming = s.referrerTrimming;
    snap.webrtc_ip_protection = s.hideIPAddressFromTrackers;
    snap.protection_level = s.privacyProtectionLevel;
    snap.content_blockers_default = s.defaultSite.contentBlockers ? 0 : 1;
    auto mediaIdx = [](const std::string& p) { return p == "Allow" ? 2 : (p == "Deny" ? 1 : 0); };
    snap.microphone_default = mediaIdx(s.defaultSite.microphone);
    snap.camera_default = mediaIdx(s.defaultSite.camera);
    for (const auto& [rawHost, rawSite] : s.perSite) {
        std::string norm = sx::privacy::NormalizeHost(rawHost);
        if (norm.empty()) continue;
        SiteSettings effective = s.siteSettingsForHost(norm);
        if ((rawSite.configuredPolicies & websitePolicyBit(WebsitePolicy::ContentBlockers)) ||
            rawSite.contentBlockers != s.defaultSite.contentBlockers) {
            if (!effective.contentBlockers) snap.content_blockers_disabled_hosts.insert(norm);
            else snap.content_blockers_enabled_hosts.insert(norm);
        }
        if (((rawSite.configuredPolicies & websitePolicyBit(WebsitePolicy::Microphone)) ||
             rawSite.microphone != s.defaultSite.microphone) && effective.microphone == "Allow") {
            snap.microphone_allowed_hosts.insert(norm);
        }
        if (((rawSite.configuredPolicies & websitePolicyBit(WebsitePolicy::Camera)) ||
             rawSite.camera != s.defaultSite.camera) && effective.camera == "Allow") {
            snap.camera_allowed_hosts.insert(norm);
        }
    }
    return snap;
}

CefRefPtr<CefListValue> buildHostCefList(const std::unordered_set<std::string>& hosts) {
    auto list = CefListValue::Create();
    size_t idx = 0;
    for (const auto& h : hosts) {
        if (!h.empty()) list->SetString(idx++, h);
    }
    return list;
}

std::string joinCommaHosts(const std::unordered_set<std::string>& hosts) {
    std::string out;
    for (const auto& h : hosts) {
        if (h.empty()) continue;
        if (!out.empty()) out.push_back(',');
        out.append(h);
    }
    return out;
}

CefRefPtr<CefDictionaryValue> buildPrivacyConfigDict(const sx::privacy::PolicySnapshot& snap, bool isPrivate) {
    auto& engine = sx::privacy::SXPrivacyEngine::Shared();
    auto dict = CefDictionaryValue::Create();
    dict->SetBool("is_private", isPrivate);
    dict->SetString("session_salt", isPrivate ? engine.IncognitoSessionSalt() : engine.NormalSessionSalt());
    dict->SetBool("fp_enabled", snap.advanced_fingerprint);
    dict->SetInt("fp_scope", snap.advanced_fingerprint_scope);
    dict->SetBool("gpc_enabled", snap.global_privacy_control);
    dict->SetInt("level", snap.protection_level);
    dict->SetInt("cb_default", snap.content_blockers_default);
    dict->SetInt("mic_default", snap.microphone_default);
    dict->SetInt("cam_default", snap.camera_default);
    dict->SetList("disabled_hosts", buildHostCefList(snap.content_blockers_disabled_hosts));
    dict->SetList("enabled_hosts", buildHostCefList(snap.content_blockers_enabled_hosts));
    dict->SetList("mic_allowed_hosts", buildHostCefList(snap.microphone_allowed_hosts));
    dict->SetList("cam_allowed_hosts", buildHostCefList(snap.camera_allowed_hosts));
    return dict;
}

void populatePrivacyExtraInfo(CefRefPtr<CefDictionaryValue> extra, const sx::privacy::PolicySnapshot& snap, bool isPrivate) {
    if (!extra) return;
    auto& engine = sx::privacy::SXPrivacyEngine::Shared();
    extra->SetBool("sx_privacy_is_private", isPrivate);
    extra->SetBool("sx_privacy_fp_enabled", snap.advanced_fingerprint);
    extra->SetInt("sx_privacy_fp_scope", snap.advanced_fingerprint_scope);
    extra->SetBool("sx_privacy_gpc_enabled", snap.global_privacy_control);
    extra->SetInt("sx_privacy_level", snap.protection_level);
    extra->SetInt("sx_privacy_cb_default", snap.content_blockers_default);
    extra->SetInt("sx_privacy_mic_default", snap.microphone_default);
    extra->SetInt("sx_privacy_cam_default", snap.camera_default);
    extra->SetString("sx_privacy_session_salt", isPrivate ? engine.IncognitoSessionSalt() : engine.NormalSessionSalt());
    extra->SetList("sx_privacy_disabled_hosts", buildHostCefList(snap.content_blockers_disabled_hosts));
    extra->SetList("sx_privacy_enabled_hosts", buildHostCefList(snap.content_blockers_enabled_hosts));
    extra->SetList("sx_privacy_mic_allowed_hosts", buildHostCefList(snap.microphone_allowed_hosts));
    extra->SetList("sx_privacy_cam_allowed_hosts", buildHostCefList(snap.camera_allowed_hosts));
}

std::string prettyOwnerForHost(std::string_view host) {
    std::string reg = sx::privacy::RegistrableDomain(host);
    if (reg.empty()) reg = std::string(host);
    std::string label = reg.substr(0, reg.find('.'));
    if (!label.empty()) label.front() = static_cast<char>(std::toupper(static_cast<unsigned char>(label.front())));
    return label;
}

SiteSettings permissionSettings(const std::string& host) {
    auto& cfg = engineConfig();
    std::lock_guard lock(cfg.mu);
    return cfg.settings.siteSettingsForHost(host);
}

std::string permissionQuestion(uint32_t mask, const std::string& host, bool media) {
    const auto name = host.empty() ? std::string("This page") : host;
    if (!media && mask == CEF_PERMISSION_TYPE_NOTIFICATIONS)
        return "“" + name + "” wants to send you notifications.";
    std::vector<std::string> phrases;
    const bool camera = mask & (media ? uint32_t(CEF_MEDIA_PERMISSION_DEVICE_VIDEO_CAPTURE) : uint32_t(CEF_PERMISSION_TYPE_CAMERA_STREAM));
    const bool microphone = mask & (media ? uint32_t(CEF_MEDIA_PERMISSION_DEVICE_AUDIO_CAPTURE) : uint32_t(CEF_PERMISSION_TYPE_MIC_STREAM));
    if (camera && microphone) phrases.push_back("use your camera and microphone");
    else if (camera) phrases.push_back("use your camera");
    else if (microphone) phrases.push_back("use your microphone");
    if (media) {
        if (mask & (CEF_MEDIA_PERMISSION_DESKTOP_VIDEO_CAPTURE | CEF_MEDIA_PERMISSION_DESKTOP_AUDIO_CAPTURE))
            phrases.push_back("see your screen");
    } else {
        const std::pair<uint32_t, const char*> descriptions[] = {
            {CEF_PERMISSION_TYPE_CAMERA_PAN_TILT_ZOOM, "move your camera"},
            {CEF_PERMISSION_TYPE_GEOLOCATION, "use your current location"},
            {CEF_PERMISSION_TYPE_NOTIFICATIONS, "send you notifications"},
            {CEF_PERMISSION_TYPE_MIDI_SYSEX, "control and reprogram your MIDI devices"},
            {CEF_PERMISSION_TYPE_IDLE_DETECTION, "know when you’re actively using this computer"},
            {CEF_PERMISSION_TYPE_LOCAL_FONTS, "use the fonts installed on this computer"},
            {CEF_PERMISSION_TYPE_WINDOW_MANAGEMENT, "manage windows on all your displays"},
            {CEF_PERMISSION_TYPE_CLIPBOARD, "see text and images you copy"},
            {CEF_PERMISSION_TYPE_STORAGE_ACCESS | CEF_PERMISSION_TYPE_TOP_LEVEL_STORAGE_ACCESS, "use cookies and website data while you browse this page"},
            {CEF_PERMISSION_TYPE_FILE_SYSTEM_ACCESS, "edit the files and folders you choose"},
            {CEF_PERMISSION_TYPE_REGISTER_PROTOCOL_HANDLER, "open links of this type"},
            {CEF_PERMISSION_TYPE_SENSORS, "use your device’s motion sensors"},
            {CEF_PERMISSION_TYPE_LOCAL_NETWORK | CEF_PERMISSION_TYPE_LOOPBACK_NETWORK, "connect to devices on your local network"},
            {CEF_PERMISSION_TYPE_AR_SESSION | CEF_PERMISSION_TYPE_VR_SESSION | CEF_PERMISSION_TYPE_HAND_TRACKING, "use augmented or virtual reality"},
            {CEF_PERMISSION_TYPE_CAPTURED_SURFACE_CONTROL, "scroll and zoom the content you share"},
            {CEF_PERMISSION_TYPE_WEB_APP_INSTALLATION, "install a web app"},
            {CEF_PERMISSION_TYPE_IDENTITY_PROVIDER | CEF_PERMISSION_TYPE_AMBIENT_LOGIN, "use your accounts to sign you in"},
        };
        for (auto [bits, text] : descriptions) if (mask & bits) phrases.emplace_back(text);
    }
    if (phrases.empty()) phrases.emplace_back("use this feature");
    std::string joined = phrases.front();
    for (size_t i = 1; i < phrases.size(); ++i) joined += (i + 1 == phrases.size() ? " and " : ", ") + phrases[i];
    return "Allow “" + name + "” to " + joined + "?";
}
} // namespace

class SafariumCefApp : public CefApp, public CefBrowserProcessHandler {
public:
    CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }

    bool OnAlreadyRunningAppRelaunch(CefRefPtr<CefCommandLine> command, const CefString&) override {
#ifdef __APPLE__
        CefCommandLine::ArgumentList args;
        if (command) command->GetArguments(args);
        std::vector<std::string> urls;
        for (const auto& arg : args) urls.push_back(arg.ToString());
        if (openExternalArguments(urls)) return true;
#endif
        lg::triggerApplicationReopen();
        return true;
    }

#ifdef __APPLE__
    CefRefPtr<CefClient> GetDefaultClient() override {
        if (!windowClient_) windowClient_ = extensions::makeWindowClient();
        return windowClient_;
    }
#else
    CefRefPtr<CefClient> GetDefaultClient() override {
        if (!unexpectedClient_) unexpectedClient_ = new UnexpectedChromeClient();
        return unexpectedClient_;
    }
#endif
    void OnBeforeChildProcessLaunch(CefRefPtr<CefCommandLine> command) override {
        if (!command || command->GetSwitchValue("type") != "renderer") return;
#ifdef __APPLE__
        auto names = extensions::rendererNames();
        if (!names.empty()) command->AppendSwitchWithValue("sx-ext-names", names);
#endif
        auto& engine = sx::privacy::SXPrivacyEngine::Shared();
        auto snap = engine.Snapshot();
        if (!snap) return;
        command->AppendSwitchWithValue("sx-privacy-fp", snap->advanced_fingerprint ? "1" : "0");
        command->AppendSwitchWithValue("sx-privacy-scope", std::to_string(snap->advanced_fingerprint_scope));
        command->AppendSwitchWithValue("sx-privacy-gpc", snap->global_privacy_control ? "1" : "0");
        command->AppendSwitchWithValue("sx-privacy-level", std::to_string(snap->protection_level));
        command->AppendSwitchWithValue("sx-privacy-cb-default", std::to_string(snap->content_blockers_default));
        command->AppendSwitchWithValue("sx-privacy-mic-default", std::to_string(snap->microphone_default));
        command->AppendSwitchWithValue("sx-privacy-cam-default", std::to_string(snap->camera_default));
        command->AppendSwitchWithValue("sx-privacy-salt", engine.NormalSessionSalt());
        if (auto disabled = joinCommaHosts(snap->content_blockers_disabled_hosts); !disabled.empty())
            command->AppendSwitchWithValue("sx-privacy-disabled-hosts", disabled);
        if (auto enabled = joinCommaHosts(snap->content_blockers_enabled_hosts); !enabled.empty())
            command->AppendSwitchWithValue("sx-privacy-enabled-hosts", enabled);
        if (auto mic = joinCommaHosts(snap->microphone_allowed_hosts); !mic.empty())
            command->AppendSwitchWithValue("sx-privacy-mic-allowed-hosts", mic);
        if (auto cam = joinCommaHosts(snap->camera_allowed_hosts); !cam.empty())
            command->AppendSwitchWithValue("sx-privacy-cam-allowed-hosts", cam);
    }
#ifdef _WIN32
    ~SafariumCefApp() override {
        if (pumpTimer_) {
            SetThreadpoolTimer(pumpTimer_, nullptr, 0, 0);
            WaitForThreadpoolTimerCallbacks(pumpTimer_, TRUE);
            CloseThreadpoolTimer(pumpTimer_);
        }
    }
#endif

    void OnScheduleMessagePumpWork(int64_t delayMs) override {
#ifdef _WIN32
        // Wake the UI thread at the compositor deadline even when no new
        // input arrives. Only the UI thread may run CefDoMessageLoopWork.
        if (delayMs > 0) {
            if (!pumpTimer_ || delayMs > 16) return;
            std::lock_guard lock(timerMutex_);
            const auto due = std::chrono::steady_clock::now() + std::chrono::milliseconds(delayMs);
            if (due >= timerDeadline_) return;
            timerDeadline_ = due;
            LARGE_INTEGER ticks{};
            ticks.QuadPart = -delayMs * 10000;
            FILETIME timeout{ticks.LowPart, DWORD(ticks.HighPart)};
            SetThreadpoolTimer(pumpTimer_, &timeout, 0, 0);
            return;
        }
        if (!immediatePumpPending.exchange(true, std::memory_order_acq_rel)) {
            const DWORD thread = messagePumpThread.load(std::memory_order_relaxed);
            if (thread && thread != GetCurrentThreadId()) PostThreadMessageW(thread, WM_NULL, 0, 0);
        }
#elif defined(__APPLE__)
        scheduleMacMessagePumpWork(delayMs);
#else
        if (delayMs <= 0) immediatePumpPending.store(true, std::memory_order_release);
#endif
    }

    void OnBeforeCommandLineProcessing(const CefString& process_type,
                                       CefRefPtr<CefCommandLine> command_line) override {
        if (process_type.empty()) {
#ifdef __APPLE__
            command_line->AppendSwitch("use-mock-keychain");
            command_line->AppendSwitch("enable-smooth-scrolling");
            command_line->AppendSwitchWithValue("overscroll-history-navigation", "0");
#endif
            command_line->AppendSwitch("no-first-run");
            command_line->AppendSwitch("no-default-browser-check");
            command_line->AppendSwitch("disable-component-update");
            command_line->AppendSwitch("disable-domain-reliability");
            command_line->AppendSwitch("disable-background-networking");
            command_line->AppendSwitch("disable-breakpad");
            command_line->AppendSwitch("disable-metrics");
            command_line->AppendSwitch("disable-metrics-reporting");
            command_line->AppendSwitch("disable-stack-profiler");
            command_line->AppendSwitch("disable-backgrounding-occluded-windows");
            command_line->AppendSwitch("site-per-process");
            // Share renderer processes across same-site tabs while keeping strict
            // cross-site isolation (site-per-process) and profile/private boundaries.
            command_line->AppendSwitch("process-per-site");
            command_line->AppendSwitchWithValue("autoplay-policy", "no-user-gesture-required");
            auto appendFeatures = [&](const char* sw, std::string_view defaults) {
                std::string merged(defaults);
                if (command_line->HasSwitch(sw)) {
                    const std::string existing = command_line->GetSwitchValue(sw).ToString();
                    if (!existing.empty()) {
                        merged.push_back(',');
                        merged.append(existing);
                    }
                }
                command_line->AppendSwitchWithValue(sw, merged);
            };
            std::string enableFeatures = "ThirdPartyStoragePartitioning,PartitionedCookies,ProcessPerSiteUpToMainFrameThreshold,MainFrameProcessReuseAllowDevToolsAttached,MainFrameProcessReuseAllowIPAndLocalhost,MemoryPurgeInBackground,CompressParkableStrings,UseZstdForParkableStrings,V8CompileHints";
#ifdef __APPLE__
            // Leave VideoToolbox on its default pixel formats. Packed 10-bit
            // surfaces corrupt paused HDR frames when overlays force compositing.
            enableFeatures += ",TimerSlackMac,AlignWakeUps,IntensiveWakeUpThrottling,ThrottleRepeatedNoDamageFrames,ThrottleUnimportantFrameTimers,BusyLoopLessWhenCompositorGesture";
#endif
            appendFeatures("enable-features", enableFeatures);
            appendFeatures("disable-features", "PrivacySandboxAdsAPIsOverride,BrowsingTopics,InterestGroupStorage,Fledge,AttributionReportingCrossAppWeb,ConversionMeasurement,OptimizationHints,OptimizationGuideModelDownloading,InterestFeedContentSuggestions,FedCm,EnableHangWatcher,MediaRouter,BackgroundTracing,MetricsReporting,PictureInPicture,DocumentPictureInPictureAPI,AutoPictureInPicture,BrowserInitiatedAutomaticPictureInPicture");
            command_line->AppendSwitchWithValue("enable-blink-features", "CSSVideoDynamicRangeMediaQueries");
            command_line->AppendSwitchWithValue("disable-blink-features", "FedCm,WebShare,DocumentPictureInPictureAPI,DocumentPictureInPicture,PictureInPicture,AutoPictureInPicture");
            // Load persisted MV3 extensions so chrome-extension://<id>/ popups get full chrome.* APIs
#ifdef __APPLE__
            auto directories = extensions::startupDirectories();
            if (!directories.empty()) command_line->AppendSwitchWithValue("load-extension", directories);
#else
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
#endif
        }
    }

private:
#ifdef _WIN32
    static void CALLBACK wakePump(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) {
        auto& app = *static_cast<SafariumCefApp*>(context);
        std::lock_guard lock(app.timerMutex_);
        app.timerDeadline_ = std::chrono::steady_clock::time_point::max();
        if (const DWORD thread = messagePumpThread.load(std::memory_order_relaxed))
            PostThreadMessageW(thread, WM_NULL, 0, 0);
    }
    std::mutex timerMutex_;
    std::chrono::steady_clock::time_point timerDeadline_ = std::chrono::steady_clock::time_point::max();
    PTP_TIMER pumpTimer_ = CreateThreadpoolTimer(wakePump, this, nullptr);
#endif
#ifdef __APPLE__
    CefRefPtr<CefClient> windowClient_;
#else
    CefRefPtr<CefClient> unexpectedClient_;
#endif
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

static std::string decodeLocalFileUrlPath(const std::string& url) {
  if (url.rfind("file://", 0) != 0) return {};
  size_t start = 7;
  if (url.compare(start, 9, "localhost") == 0 && start + 9 < url.size() && url[start + 9] == '/') {
    start += 9;
  }
  size_t end = url.find_first_of("?#", start);
  std::string raw = (end == std::string::npos) ? url.substr(start) : url.substr(start, end - start);
  std::string out;
  out.reserve(raw.size());
  auto hexVal = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '%' && i + 2 < raw.size()) {
      int hi = hexVal(raw[i + 1]), lo = hexVal(raw[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(raw[i]);
  }
#if defined(_WIN32)
  if (out.size() >= 3 && out[0] == '/' && std::isalpha(static_cast<unsigned char>(out[1])) && out[2] == ':') {
    out.erase(out.begin());
  }
#endif
  return out;
}

static std::string lowerFileExtension(const std::string& path) {
  auto slash = path.find_last_of("/\\");
  auto dot = path.find_last_of('.');
  if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return {};
  std::string ext = path.substr(dot + 1);
  for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return ext;
}

class SXInlineBytesResourceHandler : public CefResourceHandler {
 public:
  SXInlineBytesResourceHandler(std::vector<uint8_t> bytes, std::string mimeType)
      : bytes_(std::move(bytes)), mimeType_(std::move(mimeType)) {}

  bool Open(CefRefPtr<CefRequest>, bool& handle_request, CefRefPtr<CefCallback>) override {
    handle_request = true;
    return true;
  }

  void GetResponseHeaders(CefRefPtr<CefResponse> response,
                          int64_t& response_length,
                          CefString&) override {
    response->SetMimeType(mimeType_);
    response->SetStatus(200);
    response->SetHeaderByName("Content-Disposition", "inline", true);
    response->SetHeaderByName("X-Content-Type-Options", "nosniff", true);
    response_length = static_cast<int64_t>(bytes_.size());
  }

  bool Read(void* data_out,
            int bytes_to_read,
            int& bytes_read,
            CefRefPtr<CefResourceReadCallback>) override {
    if (offset_ >= bytes_.size()) {
      bytes_read = 0;
      return false;
    }
    const size_t remaining = bytes_.size() - offset_;
    const size_t to_copy = std::min(static_cast<size_t>(bytes_to_read), remaining);
    std::memcpy(data_out, bytes_.data() + offset_, to_copy);
    offset_ += to_copy;
    bytes_read = static_cast<int>(to_copy);
    return true;
  }

  void Cancel() override {}

 private:
  std::vector<uint8_t> bytes_;
  std::string mimeType_;
  size_t offset_ = 0;
  IMPLEMENT_REFCOUNTING(SXInlineBytesResourceHandler);
};

class SXInlineFileRangeResourceHandler : public CefResourceHandler {
 public:
  SXInlineFileRangeResourceHandler(std::string path, std::string mimeType)
      : path_(std::move(path)), mimeType_(std::move(mimeType)) {}

  bool Open(CefRefPtr<CefRequest> request, bool& handle_request, CefRefPtr<CefCallback>) override {
    handle_request = true;
    std::error_code ec;
    totalSize_ = std::filesystem::file_size(path_, ec);
    if (ec) return false;
    stream_.open(path_, std::ios::binary);
    if (!stream_.is_open()) return false;
    rangeStart_ = 0;
    rangeEnd_ = totalSize_ > 0 ? totalSize_ - 1 : 0;
    isPartial_ = false;
    if (request) {
      std::string range = request->GetHeaderByName("Range").ToString();
      if (range.rfind("bytes=", 0) == 0 && totalSize_ > 0) {
        std::string spec = range.substr(6);
        auto dash = spec.find('-');
        if (dash != std::string::npos) {
          std::string a = spec.substr(0, dash);
          std::string b = spec.substr(dash + 1);
          auto comma = b.find(',');
          if (comma != std::string::npos) b.resize(comma);
          try {
            if (!a.empty()) {
              uint64_t s = std::stoull(a);
              uint64_t e = b.empty() ? (totalSize_ - 1) : std::min<uint64_t>(std::stoull(b), totalSize_ - 1);
              if (s <= e && s < totalSize_) {
                rangeStart_ = s;
                rangeEnd_ = e;
                isPartial_ = true;
              }
            } else if (!b.empty()) {
              uint64_t suffix = std::stoull(b);
              if (suffix > 0) {
                rangeStart_ = suffix >= totalSize_ ? 0 : (totalSize_ - suffix);
                rangeEnd_ = totalSize_ - 1;
                isPartial_ = true;
              }
            }
          } catch (...) {
          }
        }
      }
    }
    remaining_ = totalSize_ > 0 ? (rangeEnd_ - rangeStart_ + 1) : 0;
    stream_.seekg(static_cast<std::streamoff>(rangeStart_), std::ios::beg);
    return stream_.good();
  }

  void GetResponseHeaders(CefRefPtr<CefResponse> response,
                          int64_t& response_length,
                          CefString&) override {
    response->SetMimeType(mimeType_);
    response->SetHeaderByName("Accept-Ranges", "bytes", true);
    response->SetHeaderByName("Content-Disposition", "inline", true);
    if (isPartial_) {
      response->SetStatus(206);
      response->SetHeaderByName(
          "Content-Range",
          "bytes " + std::to_string(rangeStart_) + "-" + std::to_string(rangeEnd_) + "/" + std::to_string(totalSize_),
          true);
    } else {
      response->SetStatus(200);
    }
    response_length = static_cast<int64_t>(remaining_);
  }

  bool Read(void* data_out,
            int bytes_to_read,
            int& bytes_read,
            CefRefPtr<CefResourceReadCallback>) override {
    if (remaining_ == 0 || bytes_to_read <= 0) {
      bytes_read = 0;
      return false;
    }
    const uint64_t want = std::min<uint64_t>(static_cast<uint64_t>(bytes_to_read), remaining_);
    stream_.read(static_cast<char*>(data_out), static_cast<std::streamsize>(want));
    const std::streamsize got = stream_.gcount();
    if (got <= 0) {
      bytes_read = 0;
      return false;
    }
    remaining_ -= static_cast<uint64_t>(got);
    bytes_read = static_cast<int>(got);
    return true;
  }

  void Cancel() override {
    stream_.close();
  }

 private:
  std::string path_;
  std::string mimeType_;
  std::ifstream stream_;
  uint64_t totalSize_ = 0;
  uint64_t rangeStart_ = 0;
  uint64_t rangeEnd_ = 0;
  uint64_t remaining_ = 0;
  bool isPartial_ = false;
  IMPLEMENT_REFCOUNTING(SXInlineFileRangeResourceHandler);
};

// Each main request starts a new in-memory snapshot. Late subresources keep
// their old snapshot and cannot update a different document after navigation.
struct RequestPrivacy {
    mutable std::mutex mutex;
    PagePrivacy page;
    std::set<std::pair<std::string, std::string>> reportedCookies;
    std::set<std::pair<std::string, std::string>> reportedFingerprints;
    std::set<std::string> reportedBounces;

    void addTrackerLocked(const std::string& entityOrHost, const std::string& rawOwner,
                          const std::string& category, int delta = 1) {
        std::string entity = sx::privacy::RegistrableDomain(entityOrHost);
        if (entity.empty()) entity = sx::privacy::NormalizeHost(entityOrHost);
        if (entity.empty()) return;
        std::string owner = rawOwner;
        if (owner.empty()) {
            auto m = sx::privacy::SXPrivacyEngine::Shared().ClassifyTrackerHost(entityOrHost, 1, true);
            owner = m.matched ? m.owner_name : prettyOwnerForHost(entity);
        }
        auto row = std::find_if(page.trackers.begin(), page.trackers.end(),
            [&](const auto& t) { return t.entity == entity; });
        if (row == page.trackers.end())
            page.trackers.push_back({entity, owner, category, delta});
        else
            row->count += delta;
    }
};

struct PendingHttpsUpgradeState {
    std::mutex mutex;
    bool active = false;
    std::string originalHttpUrl;
    std::string upgradedHttpsUrl;
    std::string host;
    std::shared_ptr<RequestPrivacy> snapshot;
};

// CEF marks explicit downloads before sending their request. Hold the
// original request on the IO side while its tab asks for permission on UI.
class DownloadPermissionTask final : public CefTask {
public:
    std::function<void(CefRefPtr<CefCallback>)> check;
    CefRefPtr<CefCallback> continuation;

    void Execute() override { check(continuation); }
private:
    IMPLEMENT_REFCOUNTING(DownloadPermissionTask);
};

class SafariumResourceRequestHandler : public CefResourceRequestHandler,
                                       public CefCookieAccessFilter {
public:
    SafariumResourceRequestHandler(std::string pageHost, bool isPrivate,
                                   std::shared_ptr<RequestPrivacy> snapshot,
                                   std::shared_ptr<PendingHttpsUpgradeState> upgradeState)
        : pageHost_(std::move(pageHost)), private_(isPrivate),
          snapshot_(std::move(snapshot)), upgradeState_(std::move(upgradeState)) {}

    CefRefPtr<CefCookieAccessFilter> GetCookieAccessFilter(CefRefPtr<CefBrowser>,
                                                           CefRefPtr<CefFrame>,
                                                           CefRefPtr<CefRequest>) override {
        return this;
    }

    bool CanSendCookie(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                       CefRefPtr<CefRequest> request, const CefCookie& cookie) override {
        return evaluateCookieAccess(browser, frame, request, nullptr, cookie);
    }

    bool CanSaveCookie(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                       CefRefPtr<CefRequest> request, CefRefPtr<CefResponse> response,
                       const CefCookie& cookie) override {
        return evaluateCookieAccess(browser, frame, request, response, cookie);
    }

    CefRefPtr<CefResourceHandler> GetResourceHandler(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                                                     CefRefPtr<CefRequest> request) override {
        if (surrogate_ && request && request->GetURL().ToString() == surrogateUrl_)
            return new SXSurrogateJSResourceHandler(surrogate_);
        if (request) {
            const auto url = request->GetURL().ToString();
            const auto rtype = request->GetResourceType();
            if (url.rfind("file://", 0) == 0 &&
                (rtype == RT_MAIN_FRAME || rtype == RT_MEDIA || rtype == RT_IMAGE)) {
                const std::string path = decodeLocalFileUrlPath(url);
                const std::string ext = lowerFileExtension(path);
                std::error_code ec;
                if (!path.empty() && std::filesystem::is_regular_file(path, ec)) {
                    if ((rtype == RT_MAIN_FRAME || rtype == RT_MEDIA) &&
                        (ext == "mov" || ext == "qt" || ext == "3gp" || ext == "ts")) {
                        return new SXInlineFileRangeResourceHandler(path, "video/mp4");
                    }
                    if (rtype == RT_MAIN_FRAME && ext == "csv") {
                        std::ifstream in(path, std::ios::binary);
                        if (in.is_open()) {
                            std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)),
                                                      std::istreambuf_iterator<char>());
                            return new SXInlineBytesResourceHandler(std::move(data), "text/plain; charset=utf-8");
                        }
                    }
#if defined(__APPLE__)
                    if ((rtype == RT_MAIN_FRAME || rtype == RT_IMAGE) &&
                        (ext == "heic" || ext == "heif" || ext == "tiff" || ext == "tif")) {
                        std::vector<uint8_t> png;
                        if (transcodeMacImageFileToPNG(path, png)) {
                            return new SXInlineBytesResourceHandler(std::move(png), "image/png");
                        }
                    }
#endif
                }
            }
        }
        return nullptr;
    }

    // Shared with the UI-side intent until OnBeforeDownload. The network
    // handler must not retain the browser for the lifetime of the response.
    struct DownloadRequest {
        uint64_t id = 0;
        std::atomic_bool failed{false};
        // IO thread only. Some Chromium downloads have no request ID.
        // Remember just the next hop CEF reported for this request.
        std::string initiator;
        std::string redirectURL;
    };
    CefRefPtr<DownloadPermissionTask> downloadPermission;
    std::shared_ptr<DownloadRequest> downloadRequest;
    std::string initialLinkReferrer;

    ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser>,
                                     CefRefPtr<CefFrame>,
                                     CefRefPtr<CefRequest> request,
                                     CefRefPtr<CefCallback> callback) override {
        if (request && !initialLinkReferrer.empty()) {
            auto ref = std::exchange(initialLinkReferrer, {});
            if (request->GetReferrerURL().empty() && request->GetReferrerPolicy() != REFERRER_POLICY_NO_REFERRER) {
                const bool sameOrigin = sx::privacy::IsSameOriginURL(ref, request->GetURL().ToString());
                request->SetReferrer(ref, sameOrigin ? REFERRER_POLICY_CLEAR_REFERRER_ON_TRANSITION_CROSS_ORIGIN
                                                     : REFERRER_POLICY_ORIGIN_CLEAR_ON_TRANSITION_FROM_SECURE_TO_INSECURE);
            }
        }
        const auto result = filterRequest(request);
        if (result != RV_CONTINUE || !downloadPermission) return result;
        downloadPermission->continuation = callback;
        return CefPostTask(TID_UI, std::move(downloadPermission)) ? RV_CONTINUE_ASYNC : RV_CANCEL;
    }

    void OnResourceLoadComplete(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefRequest>,
                                CefRefPtr<CefResponse>, URLRequestStatus status, int64_t) override {
        if (status != UR_SUCCESS && downloadRequest) downloadRequest->failed = true;
    }

    ReturnValue filterRequest(CefRefPtr<CefRequest> request) {
        using namespace sx::privacy;
        if (!request) return RV_CONTINUE;
        auto url = request->GetURL().ToString();
        auto scheme = ExtractSchemeFromURL(url);
        if (scheme != "http" && scheme != "https") return RV_CONTINUE;
        const auto host = ExtractHostFromURL(url);
        const bool main = request->GetResourceType() == RT_MAIN_FRAME;
        const auto page = NormalizeHost(main ? host : pageHost_);

        auto& engine = SXPrivacyEngine::Shared();
        auto snapPtr = engine.Snapshot();
        PolicySnapshot policy = snapPtr ? *snapPtr : PolicySnapshot{};

        auto& cfg = engineConfig();
        PrivacyEngine* pe = nullptr;
        bool report = false;
        bool stripLinks = false;
        bool siteBlockers = true;
        {
            std::lock_guard lock(cfg.mu);
            pe = cfg.privacy;
            const auto& settings = cfg.settings;
            siteBlockers = settings.siteSettingsForHost(page).contentBlockers;
            stripLinks = settings.stripLinks(private_);
            report = !private_ && settings.enablePrivacyReport;
        }

        // Sec-GPC applies whenever Global Privacy Control is enabled, even if site content blockers are paused.
        if (policy.global_privacy_control) request->SetHeaderByName("Sec-GPC", "1", true);
        if (!siteBlockers || !policy.IsSiteProtectionEnabled(page)) return RV_CONTINUE;

        if (policy.referrer_trimming && policy.prevent_cross_site_tracking) {
            const auto ref = request->GetReferrerURL().ToString();
            if (!ref.empty() && !IsSameOriginURL(ref, url)) {
                const auto match = engine.ClassifyTrackerHost(host, policy.protection_level, policy.protection_level >= 1);
                const auto current = request->GetReferrerPolicy();
                if ((ExtractSchemeFromURL(ref) == "https" && scheme == "http") ||
                    (match.matched && !engine.IsSameEntity(page, host, match.entity_domain)) ||
                    current == REFERRER_POLICY_NO_REFERRER ||
                    current == REFERRER_POLICY_CLEAR_REFERRER_ON_TRANSITION_CROSS_ORIGIN) {
                    request->SetReferrer("", REFERRER_POLICY_NO_REFERRER);
                } else if (auto origin = ExtractOriginFromURL(ref); !origin.empty()) {
                    request->SetReferrer(origin, REFERRER_POLICY_ORIGIN_CLEAR_ON_TRANSITION_FROM_SECURE_TO_INSECURE);
                }
            }
        }

        const auto method = request->GetMethod().ToString();
        if (main && (method == "GET" || method == "HEAD") && !request->GetPostData()) {
            std::string modifiedUrl = url;
            if (stripLinks) {
                auto stripped = engine.StripTrackingParamsFromURL(modifiedUrl);
                if (stripped.modified) {
                    modifiedUrl = std::move(stripped.cleaned_url);
                    const int n = static_cast<int>(stripped.stripped_params.size());
                    if (snapshot_) {
                        std::lock_guard lock(snapshot_->mutex);
                        snapshot_->page.stripped += n;
                    }
                    if (report && pe) {
                        std::string detail;
                        for (size_t i = 0; i < stripped.stripped_params.size(); ++i) {
                            if (i > 0) detail.push_back(',');
                            detail.append(stripped.stripped_params[i]);
                        }
                        pe->recordEvent("trackingParamStripped", page, "", "linkTracking", detail, n);
                    }
                }
            }
            if (engine.ShouldUpgradeMainFrameToHTTPS(modifiedUrl, host, policy, private_)) {
                const std::string originalHttp = modifiedUrl;
                modifiedUrl = UpgradeURLSchemeToHTTPS(modifiedUrl);
                if (upgradeState_) {
                    std::lock_guard lock(upgradeState_->mutex);
                    upgradeState_->active = true;
                    upgradeState_->originalHttpUrl = originalHttp;
                    upgradeState_->upgradedHttpsUrl = modifiedUrl;
                    upgradeState_->host = NormalizeHost(host);
                    upgradeState_->snapshot = snapshot_;
                }
            }
            if (modifiedUrl != url) request->SetURL(modifiedUrl);
        } else if (!main && policy.prevent_cross_site_tracking && !page.empty()) {
            auto match = engine.EvaluateSubresourceBlock(url, host, page, policy);
            if (match.matched) {
                if (snapshot_) {
                    std::lock_guard lock(snapshot_->mutex);
                    auto entity = match.entity_domain.empty() ? RegistrableDomain(host) : match.entity_domain;
                    snapshot_->addTrackerLocked(entity, match.owner_name, match.category, 1);
                    ++snapshot_->page.blocked;
                }
                if (report && pe) pe->recordEvent("trackerBlocked", page, host, match.category, match.matched_domain);
                if (!match.is_surrogate_eligible) return RV_CANCEL;
                surrogate_ = engine.SurrogateScriptBody(engine.DetectSurrogateKind(url));
                surrogateUrl_ = url;
                if (!surrogate_) return RV_CANCEL;
            }
        }
        return RV_CONTINUE;
    }

    void OnResourceRedirect(CefRefPtr<CefBrowser> browser,
                            CefRefPtr<CefFrame> frame,
                            CefRefPtr<CefRequest> request,
                            CefRefPtr<CefResponse> response,
                            CefString& new_url) override {
        (void)frame; (void)response;
        using namespace sx::privacy;
        if (!request) return;
        const bool main = request->GetResourceType() == RT_MAIN_FRAME;
        const std::string oldUrl = request->GetURL().ToString();
        std::string nextUrl = new_url.ToString();
        if (nextUrl.empty()) return;
        if (downloadRequest) downloadRequest->redirectURL = nextUrl;

        const std::string oldScheme = ExtractSchemeFromURL(oldUrl);
        const std::string nextScheme = ExtractSchemeFromURL(nextUrl);
        const std::string fromHost = NormalizeHost(ExtractHostFromURL(oldUrl));
        const std::string toHost = NormalizeHost(ExtractHostFromURL(nextUrl));

        auto& engine = SXPrivacyEngine::Shared();
        // If a server redirects https://host back to http://host, remember fallback so we never loop.
        if (main && oldScheme == "https" && nextScheme == "http" && !fromHost.empty() && fromHost == toHost) {
            engine.AddSessionHTTPSFallbackHost(fromHost, private_);
            if (upgradeState_) {
                std::lock_guard lock(upgradeState_->mutex);
                if (upgradeState_->host == fromHost) upgradeState_->active = false;
            }
        }

        auto snapPtr = engine.Snapshot();
        PolicySnapshot policy = snapPtr ? *snapPtr : PolicySnapshot{};
        auto& cfg = engineConfig();
        PrivacyEngine* pe = nullptr;
        bool report = false;
        bool stripLinks = false;
        {
            std::lock_guard lock(cfg.mu);
            pe = cfg.privacy;
            stripLinks = cfg.settings.stripLinks(private_);
            report = !private_ && cfg.settings.enablePrivacyReport;
        }

        const std::string targetPage = main ? (!toHost.empty() ? toHost : fromHost) : NormalizeHost(pageHost_);
        if (!policy.IsSiteProtectionEnabled(targetPage)) return;

        if (stripLinks && (nextScheme == "http" || nextScheme == "https")) {
            auto stripped = engine.StripTrackingParamsFromURL(nextUrl);
            if (stripped.modified) {
                nextUrl = std::move(stripped.cleaned_url);
                new_url = nextUrl;
                if (downloadRequest) downloadRequest->redirectURL = nextUrl;
                const int n = static_cast<int>(stripped.stripped_params.size());
                if (snapshot_) {
                    std::lock_guard lock(snapshot_->mutex);
                    snapshot_->page.stripped += n;
                }
                if (report && pe) {
                    std::string detail;
                    for (size_t i = 0; i < stripped.stripped_params.size(); ++i) {
                        if (i > 0) detail.push_back(',');
                        detail.append(stripped.stripped_params[i]);
                    }
                    pe->recordEvent("trackingParamStripped", targetPage, "", "linkTracking", detail, n);
                }
            }
        }

        if (main && policy.prevent_cross_site_tracking && !fromHost.empty() && !toHost.empty() &&
            engine.IsBounceTrackerHost(fromHost) &&
            !engine.IsSameEntity(toHost, fromHost, RegistrableDomain(fromHost))) {
            if (browser && browser->GetHost()) {
                if (auto reqCtx = browser->GetHost()->GetRequestContext()) {
                    if (auto cm = reqCtx->GetCookieManager(nullptr)) {
                        cm->DeleteCookies("https://" + fromHost, "", nullptr);
                        cm->DeleteCookies("http://" + fromHost, "", nullptr);
                    }
                }
            }
            bool firstForNav = true;
            if (snapshot_) {
                std::lock_guard lock(snapshot_->mutex);
                firstForNav = snapshot_->reportedBounces.insert(fromHost).second;
                if (firstForNav) {
                    ++snapshot_->page.bounces;
                    ++snapshot_->page.blocked;
                    auto tm = engine.ClassifyTrackerHost(fromHost, 1, true);
                    snapshot_->addTrackerLocked(tm.matched ? tm.entity_domain : fromHost,
                                                tm.matched ? tm.owner_name : "", "bounceTracking", 1);
                }
            }
            if (firstForNav && report && pe) {
                pe->recordEvent("bounceTrackerMitigated", toHost, fromHost, "bounceTracking", fromHost);
            }
        }
    }

private:
    bool evaluateCookieAccess(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>,
                              CefRefPtr<CefRequest> request, CefRefPtr<CefResponse> response,
                              const CefCookie& cookie) {
        using namespace sx::privacy;
        auto& engine = SXPrivacyEngine::Shared();
        auto snapPtr = engine.Snapshot();
        PolicySnapshot policy = snapPtr ? *snapPtr : PolicySnapshot{};
        if (policy.block_all_cookies) return false;
        if (!request) return true;

        const std::string url = request->GetURL().ToString();
        const std::string scheme = ExtractSchemeFromURL(url);
        if (scheme != "http" && scheme != "https") return true;
        const std::string reqHost = NormalizeHost(ExtractHostFromURL(url));
        const bool main = request->GetResourceType() == RT_MAIN_FRAME;
        const std::string page = NormalizeHost(main ? reqHost : pageHost_);
        if (!policy.prevent_cross_site_tracking || page.empty() || !policy.IsSiteProtectionEnabled(page))
            return true;

        // Block Set-Cookie on 3xx bounce-tracker main-frame redirects.
        if (main) {
            if (response) {
                const int status = response->GetStatus();
                if (status >= 300 && status < 400 && engine.IsBounceTrackerHost(reqHost))
                    return false;
            }
            return true;
        }

        if (engine.IsEssentialAllowlistedHost(reqHost)) return true;

        std::string cookieDom = CefString(&cookie.domain).ToString();
        while (!cookieDom.empty() && cookieDom.front() == '.') cookieDom.erase(0, 1);
        cookieDom = NormalizeHost(cookieDom);
        if (cookieDom.empty()) cookieDom = reqHost;

        const auto tm = engine.ClassifyTrackerHost(reqHost, policy.protection_level, policy.protection_level >= 1);
        const std::string pageReg = RegistrableDomain(page);
        const std::string reqReg = RegistrableDomain(reqHost);
        const bool trackerBlocked = tm.matched && !engine.IsSameEntity(page, reqHost, tm.entity_domain);
        const bool thirdPartyBlocked = !pageReg.empty() && !reqReg.empty() && pageReg != reqReg &&
                                       !engine.IsSameEntity(page, reqHost, tm.matched ? tm.entity_domain : reqReg);
        if (!trackerBlocked && !thirdPartyBlocked) return true;

        bool firstForDomain = false;
        if (snapshot_) {
            std::lock_guard lock(snapshot_->mutex);
            firstForDomain = snapshot_->reportedCookies.insert({cookieDom, page}).second;
            if (firstForDomain) {
                ++snapshot_->page.cookies;
                ++snapshot_->page.blocked;
                snapshot_->addTrackerLocked(tm.matched ? tm.entity_domain : cookieDom,
                                            tm.matched ? tm.owner_name : "", "cookie", 1);
            }
        }
        if (firstForDomain) {
            auto& cfg = engineConfig();
            PrivacyEngine* pe = nullptr;
            bool report = false;
            {
                std::lock_guard lock(cfg.mu);
                pe = cfg.privacy;
                report = !private_ && cfg.settings.enablePrivacyReport;
            }
            if (report && pe) pe->recordEvent("cookieBlocked", page, reqHost, "cookie", cookieDom);
        }
        return false;
    }

    std::string pageHost_;
    bool private_;
    std::shared_ptr<RequestPrivacy> snapshot_;
    std::shared_ptr<PendingHttpsUpgradeState> upgradeState_;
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
        if (!browser_->IsValid()) return;
        if (index_ < urls_.size())
            browser_->GetHost()->DownloadImage(urls_[index_++], true, 64, false, this);
        else if (!small_.empty()) handler_(small_);
    }

    void OnDownloadImageFinished(const CefString&, int, CefRefPtr<CefImage> image) override {
        if (!image || image->IsEmpty()) return next();
        int w = 0, h = 0;
        auto png = image->GetAsPNG(2.0f, true, w, h);
        if (!png || !png->GetSize()) png = image->GetAsPNG(1.0f, true, w, h);
        if (!png || !png->GetSize() || !isFaviconArtworkSize(w, h)) return next();
        std::vector<uint8_t> bytes(png->GetSize());
        if (png->GetData(bytes.data(), bytes.size(), 0) != bytes.size()) return next();
        if (std::min(w,h) < 32 && index_ < urls_.size()) {
            if (w * h > smallArea_) {
                smallArea_ = w * h;
                small_ = std::move(bytes);
            }
            return next();
        }
        handler_(w * h < smallArea_ ? small_ : bytes);
    }
private:
    std::vector<uint8_t> small_;
    int smallArea_ = 0;
    CefRefPtr<CefBrowser> browser_;
    std::vector<CefString> urls_;
    Handler handler_;
    size_t index_ = 0;
    IMPLEMENT_REFCOUNTING(FaviconDownload);
};

#if defined(__APPLE__)
static std::vector<uint8_t> decodeBase64Bytes(std::string_view input) {
    static const int8_t lut[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-2,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };
    // CEF sends an unbroken base64 string. Decode complete quartets,
    // then keep the existing tolerance for padding and skipped characters.
    std::vector<uint8_t> out((input.size() / 4) * 3);
    size_t written = 0;
    while (input.size() >= 4) {
        const auto* p = reinterpret_cast<const unsigned char*>(input.data());
        const int a = lut[p[0]], b = lut[p[1]], c = lut[p[2]], d = lut[p[3]];
        if ((a | b | c | d) < 0) break;
        out[written++] = uint8_t((a << 2) | (b >> 4));
        out[written++] = uint8_t((b << 4) | (c >> 2));
        out[written++] = uint8_t((c << 6) | d);
        input.remove_prefix(4);
    }
    out.resize(written);
    uint32_t val = 0;
    int valb = -8;
    for (unsigned char c : input) {
        const int8_t d = lut[c];
        if (d < 0) {
            if (d == -2) break;
            continue;
        }
        val = (val << 6) | uint32_t(d);
        valb += 6;
        if (valb >= 0) {
            out.push_back(uint8_t((val >> valb) & 0xFFu));
            valb -= 8;
        }
    }
    return out;
}

static dispatch_queue_t macSnapshotDecodeQueue() {
    static dispatch_queue_t q = dispatch_queue_create("com.safarium.backdrop-decode", DISPATCH_QUEUE_SERIAL);
    return q;
}
#endif

class SafariumCefClient : public CefClient,
                          public CefDevToolsMessageObserver,
                          public CefLifeSpanHandler,
                          public CefRenderHandler,
                          public CefDisplayHandler,
                          public CefLoadHandler,
                          public CefFindHandler,
                          public CefDownloadHandler,
                          public CefRequestHandler,
                          public CefContextMenuHandler,
                          public CefJSDialogHandler,
                          public CefPermissionHandler,
                          public CefDialogHandler,
                          public CefInputHandler,
                          public CefKeyboardHandler {
public:
    SafariumCefClient(int widthPt, int heightPt, float scaleFactor, WebTabCallbacks cbs,
                      std::string initialUrl = {})
        : widthPt_(std::max(1, widthPt)),
          heightPt_(std::max(1, heightPt)),
          scaleFactor_(std::max(1.0f, scaleFactor)),
          darkMode_(cbs.initialDarkMode),
          tabActive_(cbs.startActive),
          hasEverBeenActivated_(cbs.startActive),
          pendingMainFrameBrowserInitiated_(cbs.initialNavigationBrowserInitiated),
          initialLinkTarget_(cbs.initialLinkReferrer.empty() ? std::string{} : initialUrl),
          pendingMainFrameUrl_(initialUrl),
          browserNavigationUrl_(cbs.initialNavigationBrowserInitiated ? std::move(initialUrl) : std::string{}),
          windowedTopInset_(std::max(0, cbs.initialTopInset)),
          refractiveGlass_(cbs.initialRefractiveGlass),
          private_(cbs.privateMode), callbacks_(std::move(cbs)) {
        ++outstandingBrowsers;
        std::lock_guard lock(liveClientsMutex);
        liveClients.insert(this);
    }

    ~SafariumCefClient() override {
        {
            std::lock_guard lock(liveClientsMutex);
            liveClients.erase(this);
        }
        // A rejected creation request never receives OnBeforeClose.
        if (!closed_) --outstandingBrowsers;
#if defined(__APPLE__)
        snapshotObserverReg_ = nullptr;
        if (nativeContainer_) {
            destroyMacNativeTabContainer(nativeContainer_);
            nativeContainer_ = 0;
        }
#endif
    }

    bool OnDevToolsMessage(CefRefPtr<CefBrowser>, const void*, size_t) override { return false; }
    void OnDevToolsEvent(CefRefPtr<CefBrowser> browser, const CefString& method,
                         const void* params, size_t size) override {
#if defined(__APPLE__)
        if (detached_.load() || !params || !size) return;
        if (method == "Page.screencastFrame") {
            if (!liveBackdropStreaming_) return;
            std::string payload(static_cast<const char*>(params), size);
            int sessionId = 0;
            if (const size_t sp = payload.find("\"sessionId\":"); sp != std::string::npos) {
                sessionId = std::atoi(payload.c_str() + sp + 12);
            }
            CefRefPtr<SafariumCefClient> self(this);
            if (sessionId > 0) {
                // A synchronous reply can re-enter Chromium's observer list. Acknowledge
                // every frame after this callback returns, including skipped decodes.
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (self->detached_.load(std::memory_order_acquire) || !self->liveBackdropStreaming_) return;
                    auto current = self->browser();
                    auto host = current ? current->GetHost() : nullptr;
                    if (!host) return;
                    auto ack = CefDictionaryValue::Create();
                    ack->SetInt("sessionId", sessionId);
                    host->ExecuteDevToolsMethod(0, "Page.screencastFrameAck", ack);
                });
            }
            if (screencastDecodeInFlight_.exchange(true, std::memory_order_acq_rel)) return;
            const std::string key = "\"data\":\"";
            const size_t pos = payload.find(key);
            if (pos == std::string::npos) {
                screencastDecodeInFlight_.store(false, std::memory_order_release);
                return;
            }
            const size_t start = pos + key.size();
            const size_t end = payload.find('"', start);
            if (end == std::string::npos || end <= start) {
                screencastDecodeInFlight_.store(false, std::memory_order_release);
                return;
            }
            const auto b64 = std::make_shared<const std::string>(payload.data() + start, end - start);
            const auto pageRevision = nativePageRevision_;
            dispatch_async(macSnapshotDecodeQueue(), ^{
                auto release = [&] { self->screencastDecodeInFlight_.store(false, std::memory_order_release); };
                if (self->detached_.load(std::memory_order_acquire) || !self->liveBackdropStreaming_) {
                    release();
                    return;
                }
                auto encoded = decodeBase64Bytes(*b64);
                if (encoded.empty()) { release(); return; }
                CefSurfaceStats stats{};
                auto surface = self->surfacePool_.decodeEncodedImageToSurface(
                    encoded.data(), encoded.size(), true, stats);
                if (!surface || stats.width <= 0 || stats.height <= 0) { release(); return; }
                {
                    std::lock_guard<std::mutex> lk(self->mu_);
                    if (pageRevision != self->nativePageRevision_) { release(); return; }
                    self->pendingDirtyMinY_ = 0;
                    self->pendingSurface_ = surface;
                    self->pendingPixels_.clear();
                    self->pendingW_ = stats.width;
                    self->pendingH_ = stats.height;
                    self->frameDirty_ = true;
                    self->lastFrameStdDev_ = stats.stdDev;
                    if (stats.hasBand) {
                        self->headingBandMeanLum_ = stats.bandMean;
                        self->headingBandMaxLum_ = stats.bandMax;
                        self->headingBandMinLum_ = stats.bandMin;
                        self->hasHeadingBandSample_ = true;
                    }
                    if (stats.stdDev > 2.0f) self->hasCapturedBackgroundFrame_ = true;
                }
                release();
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (!self->detached_.load(std::memory_order_acquire) && self->callbacks_.onFrameReady) {
                        self->callbacks_.onFrameReady();
                    }
                });
            });
            return;
        }
        if (!layerTreeEnabled_ || method != "LayerTree.layerTreeDidChange") return;
        if (paintRefreshPending_) return;

        // Fast 80ms recapture on the first paint after a quiet period (>600ms),
        // during the initial post-navigation/activation window, or while no
        // meaningful frame exists (catches SPA splash replacements and instant
        // post-overscroll/click toolbar color updates). Only coalesce continuous
        // back-to-back animation/timer repaints so GPU readbacks do not fire 12x/s.
        const auto now = std::chrono::steady_clock::now();
        bool hasMeaningful = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            hasMeaningful = hasCapturedBackgroundFrame_;
        }
        if (hasMeaningful && macSupportsNativeTopContentInset()) {
            if (layerTreeBurstWindowStart_.time_since_epoch().count() == 0 ||
                (now - layerTreeBurstWindowStart_) >= std::chrono::milliseconds(500)) {
                layerTreeBurstWindowStart_ = now;
                layerTreeBurstCount_ = 1;
            } else if (++layerTreeBurstCount_ >= 12) {
                layerTreeBurstPaused_ = true;
                layerTreeBurstCount_ = 0;
                syncLayerTree(browser);
                return;
            }
        }
        const bool afterQuiet = lastPaintEventAt_.time_since_epoch().count() == 0 ||
            (now - lastPaintEventAt_) >= std::chrono::milliseconds(600);
        const bool inSettleWindow = !hasMeaningful || afterQuiet ||
            (now - lastPaintBurstAt_) < std::chrono::milliseconds(2500);
        int64_t delayMs = 80;
        if (!inSettleWindow) {
            const auto minGap = std::chrono::milliseconds(steadyPaintCooldownMs_);
            const auto elapsed = now - lastPaintSnapshotAt_;
            if (elapsed < minGap) {
                delayMs = std::max<int64_t>(120, std::chrono::duration_cast<std::chrono::milliseconds>(minGap - elapsed).count());
            } else {
                delayMs = 200;
            }
        }

        // A site can replace its loading screen without navigating or scrolling.
        // A screenshot itself also changes the layer tree, but not the paint
        // count. Watch the document layer, ignoring composited video and HUDs.
        Json tree;
        if (!Json::parse(std::string(static_cast<const char*>(params), size), tree)) return;
        const Json* document = nullptr;
        double area = 0;
        for (const auto& layer : tree.get("layers").aval) {
            if (!layer.get("drawsContent").asBool()) continue;
            const double pixels = layer.get("width").asDouble() * layer.get("height").asDouble();
            if (pixels > area) {
                area = pixels;
                document = &layer;
            }
        }
        if (!document) return;
        auto layerId = document->get("layerId").asString();
        const int paints = document->get("paintCount").asInt();
        // A new LayerTree subscription starts with reset paint counters.
        // The scheduled post-pinch capture already covers its initial state.
        if (awaitingPaintBaseline_) {
            awaitingPaintBaseline_ = false;
            if (now < deferCaptureUntil_) {
                documentLayer_ = std::move(layerId);
                documentPaints_ = paints;
                return;
            }
        }
        if (layerId == documentLayer_ && paints == documentPaints_) return;
        documentLayer_ = std::move(layerId);
        documentPaints_ = paints;
        lastPaintEventAt_ = now;
        if (afterQuiet) steadyPaintCooldownMs_ = 800;
        paintRefreshPending_ = true;
        CefRefPtr<SafariumCefClient> self(this);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delayMs * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            self->paintRefreshPending_ = false;
            if (self->layerTreeEnabled_ && !self->detached_.load() && self->nativeContainer_) {
                const auto fireNow = std::chrono::steady_clock::now();
                self->lastPaintSnapshotAt_ = fireNow;
                if ((fireNow - self->lastPaintBurstAt_) >= std::chrono::milliseconds(2500)) {
                    self->steadyPaintCooldownMs_ = std::min(2500, self->steadyPaintCooldownMs_ + 500);
                } else {
                    self->steadyPaintCooldownMs_ = 800;
                }
                self->requestBackgroundSnapshot();
            }
        });
#else
        (void)method; (void)params; (void)size;
#endif
    }
    void OnDevToolsMethodResult(CefRefPtr<CefBrowser> browser, int message_id, bool success,
                                const void* result, size_t result_size) override {
#if defined(__APPLE__)
        finishNativeSnapshot(browser, message_id, success, result, result_size);
#else
        (void)browser; (void)message_id; (void)success; (void)result; (void)result_size;
#endif
    }

#if defined(__APPLE__)
    // Navigation can discard a pending capture without a reply. Complete
    // its waiters and let the queued capture run for the new document.
    void expireNativeSnapshot() {
        if (pendingSnapshotCmdId_ && std::chrono::steady_clock::now() >= snapshotDeadline_)
            finishNativeSnapshot(browser(), pendingSnapshotCmdId_, false, nullptr, 0);
    }

    void finishNativeSnapshot(CefRefPtr<CefBrowser> browser, int message_id, bool success,
                              const void* result, size_t result_size) {
        std::vector<WebTab::LiveFrameCallback> waiters;
        bool queuedFollowUp = false;
        bool rehideAfterCapture = false;
        bool decodeAsCpuThumb = false;
        uint64_t pageRevision = 0;
        CefCaptureViewport viewport;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (message_id == 0 || message_id != pendingSnapshotCmdId_) return;
            pageRevision = pendingSnapshotPageRevision_;
            viewport = pendingSnapshotViewport_;
            pendingSnapshotCmdId_ = 0;
            snapshotInFlight_ = false;
            decodeAsCpuThumb = pendingSnapshotThumbnailOnly_;
            pendingSnapshotThumbnailOnly_ = false;
            waiters = std::move(activeSnapshotWaiters_);
            activeSnapshotWaiters_.clear();
            queuedFollowUp = snapshotQueuedAfterInFlight_ || !queuedSnapshotWaiters_.empty();
            snapshotQueuedAfterInFlight_ = false;
            if (!queuedFollowUp && nativeTempUnhidden_ && !tabActive_ && !frameObserver_) {
                nativeTempUnhidden_ = false;
                rehideAfterCapture = true;
            }
        }
        if (rehideAfterCapture && browser && browser->GetHost()) {
            browser->GetHost()->WasHidden(true);
            if (nativeContainer_) notifyMacNativeTabHidden(nativeContainer_);
        }
        auto failWaiters = [waiters](CefRefPtr<SafariumCefClient> self, bool runFollowUp) {
            if (!waiters.empty()) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    // Keep the client alive through callbacks owned by this capture.
                    (void)self;
                    for (const auto& cb : waiters) if (cb) cb(nullptr, 0, 0);
                });
            }
            if (runFollowUp && self && !self->detached_.load(std::memory_order_acquire)) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (!self->detached_.load(std::memory_order_acquire))
                        self->requestNativeBackdropSnapshot(nullptr, true);
                });
            }
        };
        CefRefPtr<SafariumCefClient> self(this);
        if (!success || !result || result_size == 0 || pageRevision != nativePageRevision_ ||
            detached_.load(std::memory_order_acquire)) {
            failWaiters(self, queuedFollowUp);
            return;
        }
        // CEF owns the result until this callback returns. Copy just the
        // encoded image once for the asynchronous decode queue.
        const std::string_view payload(static_cast<const char*>(result), result_size);
        const std::string key = "\"data\":\"";
        const size_t pos = payload.find(key);
        if (pos == std::string::npos) { failWaiters(self, queuedFollowUp); return; }
        const size_t start = pos + key.size();
        const size_t end = payload.find('"', start);
        if (end == std::string::npos || end <= start) { failWaiters(self, queuedFollowUp); return; }
        const auto b64 = std::make_shared<const std::string>(payload.data() + start, end - start);
        const uint64_t expectedGen = frameReleaseGen_.load(std::memory_order_acquire);
        dispatch_async(macSnapshotDecodeQueue(), ^{
            if (self->detached_.load(std::memory_order_acquire)) {
                failWaiters(self, false);
                return;
            }
            if (self->frameReleaseGen_.load(std::memory_order_acquire) != expectedGen && waiters.empty()) {
                std::lock_guard<std::mutex> lk(self->mu_);
                if (!self->tabActive_ && !self->frameObserver_) {
                    // Releasing a background thumbnail does not cancel the
                    // full-size overview capture queued behind it.
                    failWaiters(self, queuedFollowUp);
                    return;
                }
            }
            auto encoded = decodeBase64Bytes(*b64);
            if (encoded.empty()) { failWaiters(self, queuedFollowUp); return; }
            CefSurfaceStats stats{};
            std::shared_ptr<lg::NativeImageSurface> surface;
            std::vector<uint8_t> cpuBgra;
            if (decodeAsCpuThumb) {
                if (!decodeMacEncodedImageToBGRA(encoded.data(), encoded.size(), cpuBgra, stats,
                                                 viewport.cropTopFraction) ||
                    stats.width <= 0 || stats.height <= 0) {
                    failWaiters(self, queuedFollowUp);
                    return;
                }
            } else {
                // Keep the original full viewport bytes for history. The
                // small toolbar stream and overview thumbnails never enter it.
                auto data = std::make_shared<const std::vector<uint8_t>>(std::move(encoded));
                surface = self->surfacePool_.decodeEncodedImageToSurface(
                    data->data(), data->size(), true, stats, data, viewport);
                if (!surface || stats.width <= 0 || stats.height <= 0) {
                    failWaiters(self, queuedFollowUp);
                    return;
                }
            }
            WebTab::FrameObserver observer;
            bool dropStale = false;
            {
                std::lock_guard<std::mutex> lk(self->mu_);
                // A document can commit while the JPEG is being decoded.
                // A background capture can finish after selection. Never install
                // a thumbnail as a live frame, even for a single paint.
                if (pageRevision != self->nativePageRevision_ ||
                    (decodeAsCpuThumb && (self->tabActive_ || self->frameObserver_))) {
                    failWaiters(self, queuedFollowUp);
                    return;
                }
                if (self->frameReleaseGen_.load(std::memory_order_acquire) != expectedGen &&
                    !self->tabActive_ && !self->frameObserver_ && waiters.empty()) {
                    dropStale = true;
                } else {
                    self->pendingDirtyMinY_ = 0;
                    if (decodeAsCpuThumb) {
                        self->pendingSurface_.reset();
                        self->pendingPixels_.swap(cpuBgra);
                    } else {
                        self->pendingSurface_ = surface;
                        std::vector<uint8_t>().swap(self->pendingPixels_);
                    }
                    self->pendingW_ = stats.width;
                    self->pendingH_ = stats.height;
                    self->frameDirty_ = true;
                    self->lastFrameStdDev_ = stats.stdDev;
                    if (stats.hasBand) {
                        self->headingBandMeanLum_ = stats.bandMean;
                        self->headingBandMaxLum_ = stats.bandMax;
                        self->headingBandMinLum_ = stats.bandMin;
                        self->hasHeadingBandSample_ = true;
                    }
                    if (stats.stdDev > 2.0f) self->hasCapturedBackgroundFrame_ = true;
                    observer = self->frameObserver_;
                }
            }
            if (dropStale) {
                surface.reset();
                self->surfacePool_.clear();
                failWaiters(self, queuedFollowUp);
                return;
            }
            dispatch_async(dispatch_get_main_queue(), ^{
                for (const auto& cb : waiters) if (cb) cb(surface, stats.width, stats.height);
                if (!self->detached_.load(std::memory_order_acquire)) {
                    // A capture started before the current header appeared cannot
                    // settle it, even if decoding finishes after the change.
                    if (surface && pageRevision == self->nativePageRevision_ &&
                        self->opaqueHeaderSince_ && viewport.requestedAt >= *self->opaqueHeaderSince_ &&
                        !self->stickyHeaderSnapshotSettled_) {
                        self->stickyHeaderSnapshotSettled_ = true;
                        self->syncLayerTree(self->browser());
                    }
                    if (observer && surface) observer(nullptr, stats.width, stats.height, surface);
                    if (self->callbacks_.onFrameReady) self->callbacks_.onFrameReady();
                    if (queuedFollowUp) self->requestNativeBackdropSnapshot(nullptr, true);
                }
            });
        });
    }

    // Chromium serializes the whole layer tree on compositor updates, even
    // when the toolbar cannot see the moving pixels. Stop that work at the
    // source. Header changes arrive independently from the renderer helper.
    void syncLayerTree(CefRefPtr<CefBrowser> browser) {
        const bool burstPaused = macSupportsNativeTopContentInset() && layerTreeBurstPaused_;
        const bool enable = watchNativePaints_ && !pinchInteractionActive_.load() &&
                            !stickyHeaderSnapshotSettled_ && !burstPaused;
        if (enable == layerTreeEnabled_ || !browser || !browser->GetHost()) return;
        layerTreeEnabled_ = enable;
        browser->GetHost()->ExecuteDevToolsMethod(0, enable ? "LayerTree.enable" : "LayerTree.disable", nullptr);
    }

    void resumeLayerTreeForInteraction() {
        if (!nativeContainer_) return;
        layerTreeBurstCount_ = 0;
        layerTreeBurstWindowStart_ = {};
        if (std::exchange(layerTreeBurstPaused_, false)) {
            syncLayerTree(browser());
        }
    }

    void watchNativePaints(CefRefPtr<CefBrowser> browser, bool active) {
        active = active && !nativeFullscreen_;
        if (!nativeContainer_ || watchNativePaints_ == active || !browser || !browser->GetHost()) return;
        awaitingPaintBaseline_ = false;
        watchNativePaints_ = active;
        documentLayer_.clear();
        syncLayerTree(browser);
    }

    void setLiveBackdropStreaming(bool active) {
        active = active && !nativeFullscreen_ && !detached_.load(std::memory_order_acquire);
        if (!nativeContainer_ || liveBackdropStreaming_ == active) return;
        auto b = browser();
        auto host = b ? b->GetHost() : nullptr;
        if (!host) {
            liveBackdropStreaming_ = false;
            return;
        }
        liveBackdropStreaming_ = active;
        if (active) {
            if (!snapshotObserverReg_) snapshotObserverReg_ = host->AddDevToolsMessageObserver(this);
            auto params = CefDictionaryValue::Create();
            params->SetString("format", "jpeg");
            params->SetInt("quality", 65);
            params->SetInt("maxWidth", 640);
            params->SetInt("maxHeight", 400);
            params->SetInt("everyNthFrame", 1);
            host->ExecuteDevToolsMethod(0, "Page.startScreencast", params);
        } else {
            host->ExecuteDevToolsMethod(0, "Page.stopScreencast", nullptr);
            requestBackgroundSnapshot();
        }
    }

    void setNativeContainer(uintptr_t handle) { nativeContainer_ = handle; }
    uintptr_t nativeContainer() const { return nativeContainer_; }

    // A native child paints directly to its window. LoadEnd can precede its
    // first useful paint, leaving the swipe preview blank until another capture.
    void scheduleNativePageSnapshot(unsigned attempt = 0) {
        if (attempt == 0) {
            std::lock_guard<std::mutex> lk(mu_);
            if (hasCapturedBackgroundFrame_) return;
        }
        static constexpr int delaysMs[] = {40, 120, 200, 360};
        const auto revision = nativePageRevision_;
        CefRefPtr<SafariumCefClient> self(this);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(delaysMs[attempt]) * NSEC_PER_MSEC),
                       dispatch_get_main_queue(), ^{
            if (self->detached_.load() || !self->nativeContainer_ ||
                self->nativePageRevision_ != revision) return;
            {
                std::lock_guard<std::mutex> lk(self->mu_);
                if ((attempt > 0 && !self->tabActive_) || self->hasCapturedBackgroundFrame_) return;
            }
            self->requestNativeBackdropSnapshot();
            if (attempt + 1 < std::size(delaysMs)) self->scheduleNativePageSnapshot(attempt + 1);
        });
    }

    void scheduleNativeZoomSnapshot() {
        if (!nativeContainer_) return;
        const auto gen = ++zoomSnapshotGen_;
        const auto revision = nativePageRevision_;
        requestBackgroundSnapshot();
        static constexpr int delaysMs[] = {60, 180};
        CefRefPtr<SafariumCefClient> self(this);
        for (int delayMs : delaysMs) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(delayMs) * NSEC_PER_MSEC),
                           dispatch_get_main_queue(), ^{
                if (self->detached_.load() || !self->nativeContainer_ ||
                    self->nativePageRevision_ != revision ||
                    self->zoomSnapshotGen_ != gen) return;
                {
                    std::lock_guard<std::mutex> lk(self->mu_);
                    if (!self->tabActive_) return;
                }
                if (self->isNavigationBusy()) return;
                self->requestBackgroundSnapshot();
            });
        }
    }

    void requestNativeBackdropSnapshot(WebTab::LiveFrameCallback done = nullptr, bool highQuality = false) {
        if (!nativeContainer_ || detached_.load(std::memory_order_acquire)) {
            if (done) done(nullptr, 0, 0);
            return;
        }
        auto invokeStart = [self = CefRefPtr<SafariumCefClient>(this), done = std::move(done), highQuality]() mutable {
            if (self->detached_.load(std::memory_order_acquire)) {
                if (done) done(nullptr, 0, 0);
                return;
            }
            CefRefPtr<CefBrowser> b;
            bool needTempUnhide = false;
            bool thumbnailOnly = false;
            {
                std::lock_guard<std::mutex> lk(self->mu_);
                if (!self->browser_) {
                    if (done) done(nullptr, 0, 0);
                    return;
                }
                if (self->snapshotInFlight_) {
                    self->snapshotQueuedAfterInFlight_ = true;
                    if (done) self->queuedSnapshotWaiters_.push_back(std::move(done));
                    return;
                }
                b = self->browser_;
                self->snapshotInFlight_ = true;
                self->activeSnapshotWaiters_ = std::move(self->queuedSnapshotWaiters_);
                self->queuedSnapshotWaiters_.clear();
                if (done) self->activeSnapshotWaiters_.push_back(std::move(done));
                thumbnailOnly = !self->tabActive_ && !self->frameObserver_ && !highQuality;
                if (!self->tabActive_ && !self->frameObserver_ && !self->nativeTempUnhidden_) {
                    self->nativeTempUnhidden_ = true;
                    needTempUnhide = true;
                }
            }
            if (!b || !b->GetHost()) {
                std::vector<WebTab::LiveFrameCallback> failed;
                {
                    std::lock_guard<std::mutex> lk(self->mu_);
                    self->snapshotInFlight_ = false;
                    self->nativeTempUnhidden_ = false;
                    failed = std::move(self->activeSnapshotWaiters_);
                    self->activeSnapshotWaiters_.clear();
                }
                for (const auto& cb : failed) if (cb) cb(nullptr, 0, 0);
                return;
            }
            if (needTempUnhide) {
                b->GetHost()->WasHidden(false);
            }
            // A scaled screenshot clip temporarily overrides Chromium's viewport.
            // An activation, pinch or navigation can race that override. Capture
            // the current viewport as-is and downsample only the encoded image.
            auto params = CefDictionaryValue::Create();
            params->SetString("format", "jpeg");
            params->SetInt("quality", thumbnailOnly ? 82 : (highQuality ? 100 : 96));
            params->SetBool("fromSurface", true);
            params->SetBool("captureBeyondViewport", false);
            const int id = b->GetHost()->ExecuteDevToolsMethod(0, "Page.captureScreenshot", params);
            std::vector<WebTab::LiveFrameCallback> failed;
            {
                std::lock_guard<std::mutex> lk(self->mu_);
                if (id > 0) {
                    self->pendingSnapshotCmdId_ = id;
                    self->pendingSnapshotPageRevision_ = self->nativePageRevision_;
                    self->pendingSnapshotViewport_ = self->lastViewport_;
                    self->pendingSnapshotViewport_.requestedAt = std::chrono::steady_clock::now();
                    const int effInset = self->effectiveTopInsetLocked();
                    self->pendingSnapshotViewport_.cropTopFraction =
                        (effInset > 0 && self->heightPt_ > 0)
                            ? float(effInset) / float(self->heightPt_ + effInset)
                            : 0.0f;
                    self->pendingSnapshotThumbnailOnly_ = thumbnailOnly;
                    self->snapshotDeadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(750);
                } else {
                    self->snapshotInFlight_ = false;
                    if (needTempUnhide) self->nativeTempUnhidden_ = false;
                    failed = std::move(self->activeSnapshotWaiters_);
                    self->activeSnapshotWaiters_.clear();
                }
            }
            if (id <= 0) {
                if (needTempUnhide) b->GetHost()->WasHidden(true);
                for (const auto& cb : failed) if (cb) cb(nullptr, 0, 0);
            }
        };
        if (CefCurrentlyOn(TID_UI)) {
            invokeStart();
        } else {
            auto runner = std::make_shared<decltype(invokeStart)>(std::move(invokeStart));
            dispatch_async(dispatch_get_main_queue(), ^{ (*runner)(); });
        }
    }
#endif

    bool isEditableFocused() const { return editableFocused_.load(std::memory_order_acquire); }

    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
    CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
    CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
    CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
    CefRefPtr<CefFindHandler> GetFindHandler() override { return this; }
    CefRefPtr<CefDownloadHandler> GetDownloadHandler() override { return this; }
    CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
    CefRefPtr<CefContextMenuHandler> GetContextMenuHandler() override { return this; }
    CefRefPtr<CefJSDialogHandler> GetJSDialogHandler() override { return this; }
    CefRefPtr<CefPermissionHandler> GetPermissionHandler() override { return this; }
    CefRefPtr<CefDialogHandler> GetDialogHandler() override { return this; }
    CefRefPtr<CefInputHandler> GetInputHandler() override { return this; }
    CefRefPtr<CefKeyboardHandler> GetKeyboardHandler() override { return this; }

    bool handleFullscreenEscape(CefRefPtr<CefBrowser> browser) {
        if (!browser || !browser->GetHost() || !browser->GetHost()->IsFullscreen()) return false;
        // Give the native fullscreen window a chance to freeze the player before Blink relayout.
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onFullscreenEscape &&
            callbacks_.onFullscreenEscape()) return true;
        browser->GetHost()->ExitFullscreen(true);
        return true;
    }

    bool OnPreKeyboardEvent(CefRefPtr<CefBrowser> browser,
                            const CefKeyboardInputEvent& event,
                            const CefInputEventContext&,
                            bool*) override {
        if (event.type == CEF_KEY_EVENT_RAWKEYDOWN && event.windows_key_code == 0x1B) {
            constexpr uint32_t primary = CEF_EVENTFLAG_COMMAND_DOWN | CEF_EVENTFLAG_CONTROL_DOWN |
                                         CEF_EVENTFLAG_ALT_DOWN | CEF_EVENTFLAG_SHIFT_DOWN;
            if ((event.modifiers & primary) == 0) return handleFullscreenEscape(browser);
        }
        return false;
    }

    bool OnKeyboardEvent(CefRefPtr<CefBrowser>,
                         const CefKeyboardInputEvent& event,
                         const CefInputEventContext&) override {
#if defined(__APPLE__)
        if (nativeContainer_ != 0 || (event.modifiers & CEF_EVENTFLAG_COMMAND_DOWN) == 0) return true;
#else
        (void)event;
#endif
        return false;
    }

    bool OnPreKeyEvent(CefRefPtr<CefBrowser> browser,
                       const CefKeyEvent& event,
                       CefEventHandle,
                       bool*) override {
        if ((event.type == KEYEVENT_RAWKEYDOWN || event.type == KEYEVENT_KEYDOWN) &&
            (event.native_key_code == 53 || event.windows_key_code == 0x1B)) {
            constexpr uint32_t primary = EVENTFLAG_COMMAND_DOWN | EVENTFLAG_CONTROL_DOWN |
                                         EVENTFLAG_ALT_DOWN | EVENTFLAG_SHIFT_DOWN;
            if ((event.modifiers & primary) == 0) return handleFullscreenEscape(browser);
        }
        return false;
    }

    bool OnKeyEvent(CefRefPtr<CefBrowser>, const CefKeyEvent& event, CefEventHandle) override {
#if defined(__APPLE__)
        if (nativeContainer_ != 0 || (event.modifiers & EVENTFLAG_COMMAND_DOWN) == 0) return true;
#else
        (void)event;
#endif
        return false;
    }

    bool darkAppearance() {
        std::lock_guard<std::mutex> lk(mu_);
        return darkMode_;
    }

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

    bool setViewport(int w, int h, float scale) {
        w = std::max(1, w);
        h = std::max(1, h);
        scale = std::max(1.0f, scale);
#if defined(__APPLE__)
        int topInset = 0;
#endif
        bool scaleChanged = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (widthPt_ == w && heightPt_ == h && scaleFactor_ == scale) return false;
            scaleChanged = (scaleFactor_ != scale);
            widthPt_ = w;
            heightPt_ = h;
            scaleFactor_ = scale;
#if defined(__APPLE__)
            topInset = effectiveTopInsetLocked();
#endif
        }
#if defined(__APPLE__)
        if (nativeContainer_) {
            resizeMacNativeTabContainer(nativeContainer_, w, h + topInset);
        }
#endif
        if (auto b = browser()) {
            if (scaleChanged) b->GetHost()->NotifyScreenInfoChanged();
            b->GetHost()->WasResized();
        }
        return true;
    }

#if defined(__APPLE__)
    int effectiveTopInsetLocked() const {
        return (nativeContainer_ && !nativeFullscreen_) ? windowedTopInset_ : 0;
    }
#endif

    int nativeTopInset() const {
        std::lock_guard<std::mutex> lk(mu_);
#if defined(__APPLE__)
        return effectiveTopInsetLocked();
#else
        return 0;
#endif
    }

#if defined(__APPLE__)
    // Both main-frame commits and wheel delivery run on the CEF UI thread.
    bool takeNativeReloadBoundary() { return std::exchange(nativeReloadBoundary_, false); }
#endif

    void pushNativeTopContentInset(CefRefPtr<CefBrowser> browser) {
#if defined(__APPLE__)
        if (!browser) return;
        int inset = 0;
        bool glass = false;
        uintptr_t container = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            container = nativeContainer_;
            inset = effectiveTopInsetLocked();
            glass = refractiveGlass_;
        }
        if (!container || !macSupportsNativeTopContentInset()) return;
        if (auto frame = browser->GetMainFrame(); frame && frame->IsValid()) {
            auto msg = CefProcessMessage::Create("sx.top_inset");
            msg->GetArgumentList()->SetInt(0, 0);
            msg->GetArgumentList()->SetBool(1, glass);
            msg->GetArgumentList()->SetInt(2, inset);
            frame->SendProcessMessage(PID_RENDERER, msg);
        }
#else
        (void)browser;
#endif
    }

    void setNativeTopContentInset(int topInsetPx, bool refractiveGlass) {
#if defined(__APPLE__)
        topInsetPx = std::max(0, topInsetPx);
        int w = 1, h = 1;
        uintptr_t container = 0;
        CefRefPtr<CefBrowser> b;
        bool insetChanged = false;
        bool glassChanged = false;
        bool inFullscreen = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            container = nativeContainer_;
            if (!container || !macSupportsNativeTopContentInset()) return;
            inFullscreen = nativeFullscreen_;
            insetChanged = (windowedTopInset_ != topInsetPx);
            glassChanged = (refractiveGlass_ != refractiveGlass);
            if (!insetChanged && !glassChanged) return;
            windowedTopInset_ = topInsetPx;
            refractiveGlass_ = refractiveGlass;
            w = widthPt_;
            h = heightPt_;
            b = browser_;
        }
        if (inFullscreen) return;
        if (insetChanged) {
            setMacNativeTabTopInset(container, topInsetPx);
            resizeMacNativeTabContainer(container, w, h + topInsetPx);
            if (b && b->GetHost()) {
                b->GetHost()->NotifyScreenInfoChanged();
                b->GetHost()->WasResized();
            }
        }
        if (b) pushNativeTopContentInset(b);
#else
        (void)topInsetPx;
        (void)refractiveGlass;
#endif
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

    void setPinchInteractionActive(bool active) {
        pinchInteractionActive_.store(active);
#if defined(__APPLE__)
        // The last compositor update is asynchronous. A screenshot issued
        // at pinch end can still capture the preceding viewport.
        if (!active && nativeContainer_)
            deferCaptureUntil_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
        // Automatic captures are suspended during native zoom. Avoid asking
        // Chromium to serialize every compositor transform in the meantime.
        // Keep the document paint identity so resuming does not invent a paint.
        awaitingPaintBaseline_ = !active && watchNativePaints_ && nativeContainer_;
        if (!active) {
            layerTreeBurstPaused_ = false;
            layerTreeBurstCount_ = 0;
            layerTreeBurstWindowStart_ = {};
        }
        if (watchNativePaints_ && nativeContainer_) syncLayerTree(browser());
#endif
    }

    void setFrameObserver(WebTab::FrameObserver observer) {
        CefRefPtr<CefBrowser> changed;
        const bool presenting = bool(observer);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!tabActive_ && presenting != bool(frameObserver_)) changed = browser_;
            frameObserver_ = std::move(observer);
            if (presenting) {
                tempUnhiddenForSnapshot_ = false;
                tempSnapshotPaints_ = 0;
            }
        }
        if (changed && changed->GetHost()) {
            changed->GetHost()->WasHidden(!presenting);
            if (presenting) changed->GetHost()->Invalidate(PET_VIEW);
        }
    }

    // Under mu_, a consumed Windows paint belongs to the displayed image.
    // pendingPixels_ is then spare capacity, never the source of a snapshot.
    std::span<const uint8_t> currentPixelsLocked() const {
#if defined(_WIN32) && defined(LG_HAS_IMAGE_REVISION)
        if (!frameDirty_) return displayedFrame_.bgraPixels();
#endif
        return pendingPixels_;
    }

    bool copyCurrentFrameBGRA(std::vector<uint8_t>& outBgra, int& outWidthPx, int& outHeightPx) const {
        std::shared_ptr<lg::NativeImageSurface> surf;
        int w = 0, h = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (pendingSurface_ && pendingW_ > 0 && pendingH_ > 0) {
                surf = pendingSurface_;
                w = pendingW_;
                h = pendingH_;
            } else {
                const size_t expected = (pendingW_ > 0 && pendingH_ > 0)
                    ? static_cast<size_t>(pendingW_) * static_cast<size_t>(pendingH_) * 4
                    : 0;
                const auto pixels = currentPixelsLocked();
                if (expected == 0 || pixels.size() < expected) {
                    outBgra.clear();
                    outWidthPx = outHeightPx = 0;
                    return false;
                }
                outBgra.assign(pixels.begin(), pixels.begin() + static_cast<std::ptrdiff_t>(expected));
                outWidthPx = pendingW_;
                outHeightPx = pendingH_;
                return true;
            }
        }
        if (!surf->readPixelsRGBA(outBgra)) {
            outBgra.clear();
            outWidthPx = outHeightPx = 0;
            return false;
        }
        auto* p32 = reinterpret_cast<uint32_t*>(outBgra.data());
        const size_t count = static_cast<size_t>(w) * static_cast<size_t>(h);
        for (size_t i = 0; i < count; ++i) {
            const uint32_t v = p32[i];
            p32[i] = (v & 0xFF00FF00u) | ((v & 0x00FF0000u) >> 16) | ((v & 0x000000FFu) << 16);
        }
        outWidthPx = w;
        outHeightPx = h;
        return true;
    }

    void getDisplayedFrameSize(int& outWidthPx, int& outHeightPx) const {
        std::lock_guard<std::mutex> lk(mu_);
#if defined(__APPLE__)
        if (nativeContainer_) {
            outWidthPx = std::max(1, static_cast<int>(std::lround(widthPt_ * scaleFactor_)));
            outHeightPx = std::max(1, static_cast<int>(std::lround(heightPt_ * scaleFactor_)));
            return;
        }
#endif
        outWidthPx = pendingW_;
        outHeightPx = pendingH_;
    }

    // Refresh independently of resize. A move between equal-DPI displays
    // or a refresh-only mode change need not change the viewport at all.
    void syncDisplayRate() {
        const auto now = std::chrono::steady_clock::now();
        if (now < nextDisplayCheck_) return;
        nextDisplayCheck_ = now + std::chrono::milliseconds(500);
        if (!tabActive_ || !browser_ || !callbacks_.displayWindow) return;
        const int hz = tabWindowRefreshRate(callbacks_.displayWindow());
        if (hz <= 0) return;
        auto host = browser_->GetHost();
        if (host && host->GetWindowlessFrameRate() != hz)
            host->SetWindowlessFrameRate(hz);
    }

    bool consumeFrame(lg::Image& outImage) {
        syncDisplayRate();
        std::shared_ptr<lg::NativeImageSurface> surf;
        std::vector<uint8_t> local;
        int w = 0, h = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            const bool needsHydrate = !outImage;
            if (pendingSurface_) {
                if (!frameDirty_ && !needsHydrate) return false;
                surf = pendingSurface_;
                w = pendingW_;
                h = pendingH_;
                consumedDirtyMinY_ = needsHydrate ? 0 : pendingDirtyMinY_;
                pendingDirtyMinY_ = 1000000;
                frameDirty_ = false;
            } else {
#if defined(_WIN32) && defined(LG_HAS_IMAGE_REVISION)
                if (!frameDirty_) {
                    if (!needsHydrate || !displayedFrame_) return false;
                    outImage = displayedFrame_;
                    return true;
                }
                if (!outImage.exchangeBGRA(pendingW_, pendingH_, pendingPixels_)) return false;
                displayedFrame_ = outImage;
                frameDirty_ = false;
                return true;
#else
                if ((!frameDirty_ && !needsHydrate) || pendingPixels_.empty()) return false;
                local.swap(pendingPixels_);
                w = pendingW_;
                h = pendingH_;
                frameDirty_ = false;
#endif
            }
        }
        if (w <= 0 || h <= 0) return false;
        if (surf) {
            return outImage.updateNativeSurface(w, h, std::move(surf));
        }
        if (!outImage || outImage.width() != w || outImage.height() != h) {
            outImage = lg::Image::fromPixels(w, h, local, lg::PixelFormat::PremultipliedBGRA8);
        } else {
            outImage.update(local, lg::PixelFormat::PremultipliedBGRA8);
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!frameDirty_ && !pendingSurface_) pendingPixels_.swap(local);
        }
        return static_cast<bool>(outImage);
    }

    void setCallbacks(WebTabCallbacks callbacks) {
        cancelPermissionRequests();
        CefRefPtr<CefJSDialogCallback> jsCb;
        CefRefPtr<CefFileDialogCallback> fileCb;
        CefRefPtr<CefRunContextMenuCallback> menuCb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            jsCb.swap(pendingJsDialog_);
            fileCb.swap(pendingFileDialog_);
            menuCb.swap(pendingContextMenu_);
        }
        if (jsCb) {
            if (callbacks_.onJsDialogReset) callbacks_.onJsDialogReset();
            jsCb->Continue(false, "");
        }
        if (fileCb) fileCb->Cancel();
        if (menuCb) menuCb->Cancel();
        callbacks_ = std::move(callbacks);
        nextDisplayCheck_ = {};
    }

    void detachCallbacks() {
        detached_.store(true, std::memory_order_release);
#if defined(__APPLE__)
        snapshotObserverReg_ = nullptr;
#endif
        cancelPermissionRequests();
        CefRefPtr<CefJSDialogCallback> jsCb;
        CefRefPtr<CefFileDialogCallback> fileCb;
        CefRefPtr<CefRunContextMenuCallback> menuCb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            callbacks_ = {};
            frameObserver_ = {};
            unresponsiveCallback_ = nullptr;
            jsCb.swap(pendingJsDialog_);
            fileCb.swap(pendingFileDialog_);
            menuCb.swap(pendingContextMenu_);
        }
        if (jsCb) jsCb->Continue(false, "");
        if (fileCb) fileCb->Cancel();
        if (menuCb) menuCb->Cancel();
    }

    void executeContextMenuCommand(int commandId) {
        CefRefPtr<CefRunContextMenuCallback> cb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cb.swap(pendingContextMenu_);
        }
        if (cb) cb->Continue(commandId, EVENTFLAG_NONE);
    }

    void cancelContextMenu() {
        CefRefPtr<CefRunContextMenuCallback> cb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cb.swap(pendingContextMenu_);
        }
        if (cb) cb->Cancel();
    }

    static bool isSafeNavigableUrl(const std::string& u) {
        if (u.empty() || u.size() > 32768) return false;
        for (unsigned char ch : u) {
            if (ch < 0x20 || ch == 0x7f) return false;
        }
        return true;
    }

    static bool isPrimaryMainFrame(const CefRefPtr<CefBrowser>& browser, const CefRefPtr<CefFrame>& frame) {
        if (!frame || !frame->IsMain()) return false;
        if (browser) {
            if (auto primary = browser->GetMainFrame()) {
                const auto frameId = frame->GetIdentifier().ToString();
                const auto primaryId = primary->GetIdentifier().ToString();
                if (!frameId.empty() && !primaryId.empty() && frameId != primaryId) return false;
            }
        }
        return true;
    }

    static std::string asciiLower(std::string s) {
        for (char& c : s) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return s;
    }

    static bool isSpeculativePrefetchOrPrerender(const CefRefPtr<CefRequest>& request) {
        if (!request) return false;
        const auto check = [](const std::string& raw) {
            if (raw.empty()) return false;
            const auto v = asciiLower(raw);
            return v.find("prefetch") != std::string::npos || v.find("prerender") != std::string::npos;
        };
        return check(request->GetHeaderByName("Sec-Purpose").ToString()) ||
               check(request->GetHeaderByName("Purpose").ToString()) ||
               check(request->GetHeaderByName("X-Moz").ToString());
    }

    static std::string stripUrlFragment(std::string_view u) {
        const auto pos = u.find('#');
        return std::string(pos == std::string_view::npos ? u : u.substr(0, pos));
    }

    static bool isNonLoadingMainFrameBrowse(std::string_view currentMainUrl,
                                            std::string_view targetUrl,
                                            const CefRefPtr<CefRequest>& request) {
        if (targetUrl.empty()) return true;
        const auto lowerPrefix = asciiLower(std::string(targetUrl.substr(0, std::min<size_t>(targetUrl.size(), 24))));
        if (lowerPrefix.starts_with("javascript:") || lowerPrefix.starts_with("chrome-error:")) return true;
        const bool isReload = request && ((request->GetTransitionType() & TT_SOURCE_MASK) == TT_RELOAD);
        const auto method = request ? asciiLower(request->GetMethod().ToString()) : std::string{};
        if (!isReload && (method.empty() || method == "get") &&
            targetUrl.find('#') != std::string_view::npos && !currentMainUrl.empty() &&
            stripUrlFragment(currentMainUrl) == stripUrlFragment(targetUrl)) {
            return true;
        }
        return false;
    }

    // CEF canonicalizes typed URLs (for example, adding the root slash).
    // Compare the canonical navigation, including its query, without the fragment.
    static bool sameNavigation(const std::string& requested, const std::string& actual) {
        if (requested.empty() || actual.empty()) return false;
        if (requested == actual) return true;
        CefURLParts lhs{}, rhs{};
        if (!CefParseURL(requested, lhs) || !CefParseURL(actual, rhs)) return false;
        auto withoutFragment = [](const cef_string_t& spec) {
            auto value = CefString(&spec).ToString();
            return value.substr(0, value.find('#'));
        };
        return withoutFragment(lhs.spec) == withoutFragment(rhs.spec);
    }

    void armPendingMainFrameNavigation(std::string url = {}, bool browserInitiated = false) {
        std::lock_guard<std::mutex> lk(mu_);
        pendingMainFrameNavigation_ = true;
        pendingMainFrameUrl_ = std::move(url);
        pendingMainFrameBrowserInitiated_ = browserInitiated;
    }

    void cancelPendingMainFrameNavigation(bool clearActiveMainLoad = false) {
        bool emitStopped = false;
        bool back = false, fwd = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            pendingMainFrameNavigation_ = false;
            pendingMainFrameUrl_.clear();
            pendingMainFrameBrowserInitiated_ = false;
            if (clearActiveMainLoad) {
                mainFrameLoading_ = false;
                browserNavigationUrl_.clear();
            }
            if (!mainFrameLoading_ && (clearActiveMainLoad || !cefIsLoading_) && reportedMainLoading_) {
                reportedMainLoading_ = false;
                emitStopped = true;
                back = lastCanGoBack_;
                fwd = lastCanGoForward_;
            }
        }
        if (emitStopped && !detached_.load(std::memory_order_acquire) && callbacks_.onLoadingStateChange) {
            callbacks_.onLoadingStateChange(false, back, fwd);
        }
    }

    static float computeFrameStdDev(const uint8_t* px, int width, int height) {
        if (!px || width <= 0 || height <= 0) return 0.0f;
        const int stepX = std::max(1, width / 48);
        const int stepY = std::max(1, height / 48);
        double sum = 0.0, sumSq = 0.0;
        int cnt = 0;
        for (int y = 0; y < height; y += stepY) {
            for (int x = 0; x < width; x += stepX) {
                const size_t off = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
                const double luma = 0.114 * px[off + 0] + 0.587 * px[off + 1] + 0.299 * px[off + 2];
                sum += luma;
                sumSq += luma * luma;
                ++cnt;
            }
        }
        if (cnt <= 0) return 0.0f;
        const double mean = sum / cnt;
        const double var = std::max(0.0, (sumSq / cnt) - (mean * mean));
        return static_cast<float>(std::sqrt(var));
    }

    void armNavigationPaintHold() {
        std::lock_guard<std::mutex> lk(mu_);
        if ((!currentPixelsLocked().empty() || pendingSurface_) && lastFrameStdDev_ > 1.8f) {
            navigationPendingCommit_ = true;
            paintHoldStartedAt_ = std::chrono::steady_clock::now();
            deferredBlankPixels_.clear();
            deferredBlankSurface_.reset();
            deferredBlankW_ = 0;
            deferredBlankH_ = 0;
        }
    }

    void releaseDeferredBlankFrameIfNeeded() {
        bool notify = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            navigationPendingCommit_ = false;
            if (holdDepartingFrame_) {
                holdDepartingFrame_ = false;
                if (!mainLoadFailed_ && deferredBlankSurface_ &&
                    deferredBlankW_ > 0 && deferredBlankH_ > 0) {
                    pendingSurface_ = std::move(deferredBlankSurface_);
                    pendingPixels_.clear();
                    pendingW_ = deferredBlankW_;
                    pendingH_ = deferredBlankH_;
                    lastFrameStdDev_ = deferredBlankStdDev_;
                    frameDirty_ = true;
                    notify = true;
                } else if (!mainLoadFailed_ && !deferredBlankPixels_.empty() &&
                    deferredBlankW_ > 0 && deferredBlankH_ > 0) {
                    pendingSurface_.reset();
                    pendingPixels_.swap(deferredBlankPixels_);
                    pendingW_ = deferredBlankW_;
                    pendingH_ = deferredBlankH_;
                    lastFrameStdDev_ = computeFrameStdDev(pendingPixels_.data(), pendingW_, pendingH_);
                    frameDirty_ = true;
                    notify = true;
                }
                deferredBlankPixels_.clear();
                deferredBlankSurface_.reset();
                deferredBlankW_ = 0;
                deferredBlankH_ = 0;
                deferredBlankStdDev_ = 0.0f;
            }
        }
        if (notify && !detached_.load(std::memory_order_acquire) && callbacks_.onFrameReady) {
            callbacks_.onFrameReady();
        }
    }

    void queueOrNavigate(const std::string& url, bool browserInitiated = true) {
        if (!isSafeNavigableUrl(url)) return;
        CefRefPtr<CefBrowser> b;
        {
            std::lock_guard<std::mutex> lk(mu_);
            b = browser_;
            if (!b) pendingUrl_ = url;
            browserNavigationUrl_ = browserInitiated ? url : std::string{};
        }
        std::string currentMainUrl;
        if (b) {
            if (auto f = b->GetMainFrame()) currentMainUrl = f->GetURL().ToString();
        }
        if (!isNonLoadingMainFrameBrowse(currentMainUrl, url, nullptr)) {
            armPendingMainFrameNavigation(url, browserInitiated);
            armNavigationPaintHold();
        }
        if (b) {
            if (auto f = b->GetMainFrame()) f->LoadURL(url);
        }
    }

    // CefLifeSpanHandler
    // The inspector client owns the cache preference until its actual
    // browser closes, including when its tab moves to a different window.
    void inspectWithoutCache(CefRefPtr<CefBrowser> page) { inspectedPage_ = page; }
    void notifyDevToolsAction(const std::string& action) {
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onDevToolsAction)
            callbacks_.onDevToolsAction(action);
    }
    void notifyDevToolsClosed() {
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onDevToolsClosed)
            callbacks_.onDevToolsClosed();
    }
    void openDevToolsLink(const std::string& url) {
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onOpenNewTab &&
            (url.starts_with("http://") || url.starts_with("https://")))
            callbacks_.onOpenNewTab(url, OpenDisposition::Default);
    }
    void setInspectedCacheDisabled(bool disabled) {
        if (!inspectedPage_ || !inspectedPage_->IsValid()) return;
        auto params = CefDictionaryValue::Create();
        params->SetBool("cacheDisabled",disabled);
        inspectedPage_->GetHost()->ExecuteDevToolsMethod(0,"Network.setCacheDisabled",params);
    }

    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
        if (detached_.load()) {
            CefPostTask(TID_UI, new CloseCreatedBrowser(browser));
            return;
        }
#ifdef __APPLE__
        if (!callbacks_.extensionPopup) extensions::registerBrowser(browser->GetIdentifier(), true);
#endif
        setInspectedCacheDisabled(true);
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
            hasCapturedBackgroundFrame_ = false;
            navigationPendingCommit_ = false;
            editableFocused_.store(false, std::memory_order_release);
            if ((!currentPixelsLocked().empty() || pendingSurface_) && lastFrameStdDev_ > 1.8f) {
                holdDepartingFrame_ = true;
                paintHoldStartedAt_ = std::chrono::steady_clock::now();
                deferredBlankPixels_.clear();
                deferredBlankSurface_.reset();
                deferredBlankW_ = 0;
                deferredBlankH_ = 0;
                deferredBlankStdDev_ = 0.0f;
            }
        }
        bool active = false;
        if (browser && callbacks_.backgroundCheck) {
            browser->GetHost()->SetAudioMuted(true);
        } else if (browser) {
            active = true;
            bool everActive = true, uMuted = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                active = tabActive_;
                everActive = hasEverBeenActivated_;
                uMuted = userMuted_;
                if (!active && !everActive) {
                    if (!uMuted) autoMutedForBackgroundLoad_ = true;
                } else {
                    hasEverBeenActivated_ = true;
                    autoMutedForBackgroundLoad_ = false;
                }
            }
            if (!active) browser->GetHost()->SetFocus(false);
            bool occluded = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                occluded = hostWindowOccluded_ && !pipActive_
#if defined(__APPLE__)
                    && !nativeFullscreen_
#endif
                ;
            }
            browser->GetHost()->WasHidden(!active || occluded);
            if (uMuted || (!active && !everActive)) browser->GetHost()->SetAudioMuted(true);
            pushBackgroundMediaGate(browser);
        }
        if (browser) {
#ifdef __APPLE__
            if (nativeContainer_ && browser->GetHost()) {
                if (macSupportsNativeTopContentInset()) {
                    setMacNativeTabTopInset(nativeContainer_, nativeTopInset());
                }
                syncMacNativeTabChildView(nativeContainer_);
                if (!active) notifyMacNativeTabHidden(nativeContainer_);
                pushNativeTopContentInset(browser);
                snapshotObserverReg_ = browser->GetHost()->AddDevToolsMessageObserver(this);
                watchNativePaints(browser, active);
                auto fp = CefDictionaryValue::Create();
                setMacNativeTabWebFocus(nativeContainer_, active);
                fp->SetBool("enabled", active);
                browser->GetHost()->ExecuteDevToolsMethod(0, "Emulation.setFocusEmulationEnabled", fp);
                if (active) browser->GetHost()->SetFocus(true);
                browser->GetHost()->NotifyScreenInfoChanged();
            }
#endif
            applyColorScheme(browser, dark);
        }
        if (browser && !pending.empty()) {
            if (auto f = browser->GetMainFrame()) f->LoadURL(pending);
        }
    }

    bool DoClose(CefRefPtr<CefBrowser> browser) override {
#if defined(__APPLE__)
        void* cefView = (browser && browser->GetHost())
            ? static_cast<void*>(browser->GetHost()->GetWindowHandle())
            : nullptr;
        if (nativeContainer_ != 0 || cefView != nullptr) {
            return detachMacNativeTabContainerFromWindow(nativeContainer_, cefView);
        }
#else
        (void)browser;
#endif
        return false;
    }

    void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
        {
            std::lock_guard lock(liveClientsMutex);
            liveClients.erase(this);
        }
#ifdef __APPLE__
        extensions::registerBrowser(browser->GetIdentifier(), false);
        snapshotObserverReg_ = nullptr;
        if (nativeContainer_) {
            destroyMacNativeTabContainer(nativeContainer_);
            nativeContainer_ = 0;
        }
#endif
        setInspectedCacheDisabled(false);
        cancelPermissionRequests();
        inspectedPage_ = nullptr;
        std::lock_guard<std::mutex> lk(mu_);
        if (browser_ && browser_->IsSame(browser)) browser_ = nullptr;
        unresponsiveCallback_ = nullptr;
        if (!closed_) {
            closed_ = true;
            --outstandingBrowsers;
        }
    }

    bool isPrivateClient() const { return private_; }

    void pushPrivacyConfig(const sx::privacy::PolicySnapshot& snap) {
        CefRefPtr<CefBrowser> b;
        {
            std::lock_guard<std::mutex> lk(mu_);
            b = browser_;
        }
        if (!b) return;
        auto dict = buildPrivacyConfigDict(snap, private_);
        std::vector<CefString> frameIds;
        b->GetFrameIdentifiers(frameIds);
        if (frameIds.empty()) {
            if (auto main = b->GetMainFrame(); main && main->IsValid()) {
                auto msg = CefProcessMessage::Create("sx_privacy_config_update");
                msg->GetArgumentList()->SetDictionary(0, dict->Copy(false));
                main->SendProcessMessage(PID_RENDERER, msg);
            }
            return;
        }
        for (const auto& fid : frameIds) {
            if (auto f = b->GetFrameByIdentifier(fid); f && f->IsValid()) {
                auto msg = CefProcessMessage::Create("sx_privacy_config_update");
                msg->GetArgumentList()->SetDictionary(0, dict->Copy(false));
                f->SendProcessMessage(PID_RENDERER, msg);
            }
        }
    }

    bool handleAppLink(const std::string& url) {
        return !url.starts_with("https:") && !url.starts_with("http:") &&
               !detached_.load(std::memory_order_acquire) && !callbacks_.extensionPopup &&
               callbacks_.onAppLink && callbacks_.onAppLink(url);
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
            const auto origin = frame ? frame->GetURL().ToString() : currentHost_;
            allowed = !cfg.settings.siteSettingsForHost(origin).popUpBlocker;
        }
        if (allowed && browser && !target_url.empty()) {
            std::string u = target_url.ToString();
            if (user_gesture && handleAppLink(u)) return true;
            if (isSafeNavigableUrl(u) && (u.rfind("https://", 0) == 0 || u.rfind("http://", 0) == 0)) {
                if (!detached_.load(std::memory_order_acquire) && callbacks_.onOpenNewTab) {
                    auto where = OpenDisposition::Default;
                    switch (target_disposition) {
                    case CEF_WOD_NEW_BACKGROUND_TAB: where = OpenDisposition::Background; break;
                    case CEF_WOD_NEW_POPUP:
                    case CEF_WOD_NEW_WINDOW: where = OpenDisposition::Window; break;
                    case CEF_WOD_OFF_THE_RECORD: where = OpenDisposition::PrivateWindow; break;
                    default: break;
                    }
                    callbacks_.onOpenNewTab(u,where);
                } else if (auto f = browser->GetMainFrame()) {
                    f->LoadURL(u);
                }
            }
        }
        return true;
    }

    // CefRenderHandler
    static uint32_t fromCefDragOps(CefRenderHandler::DragOperationsMask ops) {
        if (ops == DRAG_OPERATION_EVERY) return lg::DragOperation::Every;
        uint32_t out = lg::DragOperation::None;
        if (ops & DRAG_OPERATION_COPY)    out |= lg::DragOperation::Copy;
        if (ops & DRAG_OPERATION_LINK)    out |= lg::DragOperation::Link;
        if (ops & DRAG_OPERATION_GENERIC) out |= lg::DragOperation::Generic;
        if (ops & DRAG_OPERATION_PRIVATE) out |= lg::DragOperation::Private;
        if (ops & DRAG_OPERATION_MOVE)    out |= lg::DragOperation::Move;
        if (ops & DRAG_OPERATION_DELETE)  out |= lg::DragOperation::Delete;
        return out;
    }

    static CefRenderHandler::DragOperationsMask toCefDragOps(uint32_t ops) {
        if (ops == lg::DragOperation::Every) return DRAG_OPERATION_EVERY;
        uint32_t out = DRAG_OPERATION_NONE;
        if (ops & lg::DragOperation::Copy)    out |= DRAG_OPERATION_COPY;
        if (ops & lg::DragOperation::Link)    out |= DRAG_OPERATION_LINK;
        if (ops & lg::DragOperation::Generic) out |= DRAG_OPERATION_GENERIC;
        if (ops & lg::DragOperation::Private) out |= DRAG_OPERATION_PRIVATE;
        if (ops & lg::DragOperation::Move)    out |= DRAG_OPERATION_MOVE;
        if (ops & lg::DragOperation::Delete)  out |= DRAG_OPERATION_DELETE;
        return static_cast<CefRenderHandler::DragOperationsMask>(out);
    }

    bool StartDragging(CefRefPtr<CefBrowser> browser,
                       CefRefPtr<CefDragData> drag_data,
                       CefRenderHandler::DragOperationsMask allowed_ops,
                       int x, int y) override {
        (void)browser;
        if (detached_.load() || !drag_data || !callbacks_.onStartDragging) return false;
        lg::DragData data;
        data.isFile = drag_data->IsFile();
        data.isLink = drag_data->IsLink();
        data.isFragment = drag_data->IsFragment();
        if (data.isFile) {
            std::vector<CefString> paths;
            if (drag_data->GetFilePaths(paths)) {
                for (const auto& p : paths) {
                    auto s = p.ToString();
                    if (!s.empty()) data.filePaths.push_back(std::move(s));
                }
            }
        }
        data.url = drag_data->GetLinkURL().ToString();
        data.urlTitle = drag_data->GetLinkTitle().ToString();
        data.text = drag_data->GetFragmentText().ToString();
        data.html = drag_data->GetFragmentHtml().ToString();
        data.htmlBaseUrl = drag_data->GetFragmentBaseURL().ToString();

        lg::Image dragImg;
        lg::Vec2 hotspot{};
        if (drag_data->HasImage()) {
            CefRefPtr<CefImage> cefImg = drag_data->GetImage();
            CefPoint hs = drag_data->GetImageHotspot();
            hotspot = {float(hs.x), float(hs.y)};
            if (cefImg) {
                int pw = 0, ph = 0;
                float scale = 2.0f;
                { std::lock_guard<std::mutex> lk(mu_); scale = scaleFactor_; }
                CefRefPtr<CefBinaryValue> bin = cefImg->GetAsBitmap(
                    scale, CEF_COLOR_TYPE_RGBA_8888, CEF_ALPHA_TYPE_PREMULTIPLIED, pw, ph);
                if (bin && pw > 0 && ph > 0) {
                    size_t n = bin->GetSize();
                    if (n >= size_t(pw) * size_t(ph) * 4) {
                        std::vector<uint8_t> rgba(n);
                        bin->GetData(rgba.data(), n, 0);
                        dragImg = lg::Image::fromPixels(pw, ph, rgba, lg::PixelFormat::PremultipliedRGBA8);
                    }
                }
            }
        }
        return callbacks_.onStartDragging(data, fromCefDragOps(allowed_ops), dragImg, hotspot, x, y);
    }

    void UpdateDragCursor(CefRefPtr<CefBrowser> browser,
                          CefRenderHandler::DragOperation operation) override {
        (void)browser;
        uint32_t op = fromCefDragOps(operation);
        currentDragOp_.store(op);
        if (!detached_.load() && callbacks_.onDragCursorChange) {
            callbacks_.onDragCursorChange(op);
        }
    }

    uint32_t currentDragOperation() const { return currentDragOp_.load(); }
    void setCurrentDragOperation(uint32_t op) { currentDragOp_.store(op); }

    void GetViewRect(CefRefPtr<CefBrowser> browser, CefRect& rect) override {
        std::lock_guard<std::mutex> lk(mu_);
        rect.Set(0, 0, widthPt_, heightPt_);
    }

    bool GetScreenInfo(CefRefPtr<CefBrowser> browser, CefScreenInfo& screen_info) override {
        (void)browser;
        uintptr_t winHandle = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (callbacks_.displayWindow) winHandle = callbacks_.displayWindow();
        }
#if defined(__APPLE__)
        const bool hdrDisplay = macWindowDisplaySupportsHDR(winHandle);
#else
        (void)winHandle;
        const bool hdrDisplay = false;
#endif
        std::lock_guard<std::mutex> lk(mu_);
        screen_info.device_scale_factor = scaleFactor_;
        screen_info.depth = hdrDisplay ? 30 : 32;
        screen_info.depth_per_component = hdrDisplay ? 10 : 8;
        screen_info.is_monochrome = false;
        screen_info.rect = CefRect(0, 0, widthPt_, heightPt_);
        screen_info.available_rect = CefRect(0, 0, widthPt_, heightPt_);
        return true;
    }

    // The original renderer sends the same portable CEF messages for nested
    // scrollers, gesture ownership and frame audio. Stock CEF still supplies
    // scroll offsets and Page.getLayoutMetrics without renderer integration.
    void OnScrollOffsetChanged(CefRefPtr<CefBrowser>, double x, double y) override {
        if (!detached_.load() && callbacks_.onScrollOffset && std::isfinite(x) && std::isfinite(y))
            callbacks_.onScrollOffset(float(x),float(y));
    }
    bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                                  CefProcessId origin, CefRefPtr<CefProcessMessage> message) override {
        if (origin != PID_RENDERER || !frame || !message || detached_.load()) return false;
        const auto name = message->GetName().ToString();
        if (name == "sx.pip_frame") {
            auto region = message->GetSharedMemoryRegion();
            if (region && region->IsValid() && region->Size() >= sizeof(PipFramePacketHeader) &&
                callbacks_.onPipFrame) {
                const auto* base = static_cast<const uint8_t*>(region->Memory());
                PipFramePacketHeader hdr{};
                std::memcpy(&hdr, base, sizeof(hdr));
                if (hdr.magic == kPipFrameMagic && hdr.width > 0 && hdr.height > 0 &&
                    hdr.width <= 1920 && hdr.height <= 1080) {
                    const size_t expected = size_t(hdr.width) * size_t(hdr.height) * 4u;
                    if (region->Size() >= sizeof(hdr) + expected) {
                        callbacks_.onPipFrame(base + sizeof(hdr), int(hdr.width), int(hdr.height),
                                              (hdr.flags & 1u) != 0, hdr.seq);
                    }
                }
            }
            return true;
        }
        auto args = message->GetArgumentList();
        if (!args) return false;
        if (name == "sx.pip_event" && args->GetSize() >= 2) {
            const std::string evType = args->GetString(0).ToString();
            const std::string payload = args->GetString(1).ToString();
            const std::string fid = args->GetSize() >= 3 ? args->GetString(2).ToString()
                                                         : frame->GetIdentifier().ToString();
            if (evType == "available") {
                Json obj;
                const bool hasVideo = Json::parse(payload, obj) && obj.isObject() &&
                                      obj.get("hasVideo").asBool(false);
                bool changed = false;
                bool anyVideo = false;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    const bool before = !pipVideoFrames_.empty();
                    if (hasVideo) pipVideoFrames_.insert(fid);
                    else pipVideoFrames_.erase(fid);
                    anyVideo = !pipVideoFrames_.empty();
                    changed = (before != anyVideo);
                }
                if (changed && callbacks_.onHasVideoChange) callbacks_.onHasVideoChange(anyVideo);
                return true;
            }
            if (evType == "enter") {
                std::lock_guard<std::mutex> lk(mu_);
                activePipFrameId_ = fid;
                pipVideoFrames_.insert(fid);
            } else if (evType == "exit") {
                std::lock_guard<std::mutex> lk(mu_);
                if (activePipFrameId_ == fid) activePipFrameId_.clear();
            }
            if (callbacks_.onPipEvent) callbacks_.onPipEvent(evType, payload, fid);
            return true;
        }
        if (name == "sx.editable_focus" && args->GetSize() >= 1) {
            const bool focused = args->GetBool(0);
            // Scripted searches can blur the field before changing location.
            if (editableFocused_.exchange(focused, std::memory_order_acq_rel) && !focused)
                lastEditableBlur_ = std::chrono::steady_clock::now();
            return true;
        }
        if (name == "sx.audible" && args->GetSize() >= 1) {
            const auto id = frame->GetIdentifier().ToString();
            if (args->GetBool(0)) audibleFrames_.insert(id);
            else audibleFrames_.erase(id);
            if (callbacks_.onAudioStateChange) callbacks_.onAudioStateChange(!audibleFrames_.empty());
            return true;
        }
        if (name == "sx.native_video" && args->GetSize() >= 8) {
            if (callbacks_.onNativeVideoEvent) {
                NativeVideoEvent ev;
                ev.id = args->GetString(0).ToString();
                ev.srcUrl = args->GetString(1).ToString();
                ev.x = static_cast<float>(args->GetDouble(2));
                ev.y = static_cast<float>(args->GetDouble(3));
                ev.w = static_cast<float>(args->GetDouble(4));
                ev.h = static_cast<float>(args->GetDouble(5));
                ev.visible = args->GetBool(6);
                ev.autoplay = args->GetBool(7);
#if defined(__APPLE__)
                if (ev.id == "fullscreen-source" || ev.id == "fullscreen-enter-failed") {
                    std::lock_guard<std::mutex> lk(mu_);
                    fullscreenVideoSource_ = ev.id == "fullscreen-source" && ev.srcUrl == "video";
                }
#endif
                callbacks_.onNativeVideoEvent(ev);
            }
            return true;
        }
        if (name == "sx_privacy_request_config") {
            auto snap = sx::privacy::SXPrivacyEngine::Shared().Snapshot();
            if (snap && frame->IsValid()) {
                auto msg = CefProcessMessage::Create("sx_privacy_config_update");
                msg->GetArgumentList()->SetDictionary(0, buildPrivacyConfigDict(*snap, private_));
                frame->SendProcessMessage(PID_RENDERER, msg);
            }
            return true;
        }
        if (name == "sx_privacy_fp_event" && args->GetSize() >= 1) {
            Json payload;
            if (Json::parse(args->GetString(0).ToString(), payload) && payload.isObject()) {
                std::string api = payload.get("api").asString();
                std::string pageHost = sx::privacy::NormalizeHost(payload.get("pageHost").asString());
                std::string frameHost = sx::privacy::NormalizeHost(payload.get("frameHost").asString());
                std::shared_ptr<RequestPrivacy> snap;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (pageHost.empty()) pageHost = sx::privacy::NormalizeHost(currentHost_);
                    snap = snapshot_;
                }
                if (!api.empty() && !pageHost.empty()) {
                    const std::string probeHost = !frameHost.empty() ? frameHost : pageHost;
                    const auto tm = sx::privacy::SXPrivacyEngine::Shared().ClassifyTrackerHost(probeHost, 1, true);
                    const std::string entityKey = tm.matched ? tm.entity_domain : sx::privacy::RegistrableDomain(probeHost);
                    bool firstForApi = false;
                    if (snap) {
                        std::lock_guard lock(snap->mutex);
                        firstForApi = snap->reportedFingerprints.insert({entityKey, api}).second;
                        if (firstForApi) {
                            ++snap->page.fingerprints;
                            ++snap->page.blocked;
                            snap->addTrackerLocked(entityKey, tm.matched ? tm.owner_name : "", "fingerprinting", 1);
                        }
                    }
                    if (firstForApi && !private_) {
                        auto& cfg = engineConfig();
                        PrivacyEngine* pe = nullptr;
                        bool report = false;
                        {
                            std::lock_guard lock(cfg.mu);
                            pe = cfg.privacy;
                            report = cfg.settings.enablePrivacyReport;
                        }
                        if (report && pe)
                            pe->recordEvent("fingerprintBlocked", pageHost, probeHost, "fingerprinting", api);
                    }
                }
            }
            return true;
        }
        if (!frame->IsMain()) return false;
#ifdef __APPLE__
        if (name.starts_with("sx.cws_")) {
            if (!private_ && args->GetSize()) extensions::storeRequest(frame.get(), name, args->GetString(0).ToString());
            return true;
        }
#endif
        if (name.starts_with("sx.ext_")) {
            const auto originURL = frame->GetURL().ToString();
            const auto popup = callbacks_.extensionPopup;
            if (!originURL.starts_with("chrome-extension://")) return false;
            const auto base = originURL.substr(0, originURL.find('/', 19)) + "/";
            if (popup && base != "chrome-extension://" + popup->id + "/") return false;
            if (name == "sx.ext_tab_reload" && popup && popup->reload) popup->reload();
            if (name == "sx.ext_window_close" && popup && popup->close) popup->close();
            if (name == "sx.ext_popup_size" && popup && popup->resize && args->GetSize() >= 2) {
                double w = args->GetDouble(0), h = args->GetDouble(1);
                if (w > 0 && w <= 4096 && h > 0 && h <= 4096) popup->resize(int(std::ceil(w)), int(std::ceil(h)));
            }
            if ((name == "sx.ext_tab_create" || name == "sx.ext_window_create") && args->GetSize() && callbacks_.onOpenNewTab) {
                auto url = args->GetString(0).ToString();
#ifdef __APPLE__
                if (name == "sx.ext_window_create" && url.starts_with(base) && args->GetSize() >= 5) {
                    extensions::popout(url, private_, args->GetDouble(1), args->GetDouble(2), args->GetDouble(3), args->GetDouble(4));
                    return true;
                }
#endif
                if (isSafeNavigableUrl(url) && (url.starts_with("https://") || url.starts_with("http://") || url.starts_with(base)))
                    callbacks_.onOpenNewTab(url, name == "sx.ext_window_create" ? OpenDisposition::Window : OpenDisposition::Default);
            }
            return true;
        }
        if (name == "sx.space_scroll" && args->GetSize() >= 1) {
            if (callbacks_.onSpaceScroll)
                callbacks_.onSpaceScroll(args->GetInt(0), args->GetSize()>1 && args->GetBool(1),
                    args->GetSize()>2 ? args->GetDouble(2) : -1, args->GetSize()>3 ? args->GetDouble(3) : -1,
                    args->GetSize()>4 && args->GetBool(4));
            return true;
        }
        if (name == "sx.telemetry" && args->GetSize() >= 5) {
            if (!isPrimaryMainFrame(browser, frame)) return true;
            PageViewport v;
            v.y = args->GetDouble(0);
            v.contentHeight = args->GetDouble(1);
            v.scale = args->GetDouble(2);
            v.pinching = args->GetBool(3);
            v.height = args->GetDouble(4);
            if (args->GetSize() >= 9) {
                v.hasInnerMetrics = true;
                v.innerUp = args->GetBool(5);
                v.innerDown = args->GetBool(6);
                v.left = args->GetBool(7);
                v.right = args->GetBool(8);
            }
            if (args->GetSize() >= 10) v.consumesPinch = args->GetBool(9);
            if (args->GetSize() >= 11) v.x = args->GetDouble(10);
            if (args->GetSize() >= 12) v.pinchOnImage = args->GetBool(11);
            if (args->GetSize() >= 13) v.viewportOverlay = args->GetBool(12);
            if (args->GetSize() >= 15) {
                const auto lo = uint32_t(std::clamp(args->GetDouble(13), 0.0, 4294967295.0));
                const auto hi = uint32_t(std::clamp(args->GetDouble(14), 0.0, 4294967295.0));
                v.fixedTopMask = uint64_t(lo) | (uint64_t(hi) << 32);
            }
            if (args->GetSize() >= 16) {
                const double fh = args->GetDouble(15);
                if (std::isfinite(fh)) v.fixedHeaderHeight = float(std::clamp(fh, 0.0, 220.0));
            }
            if (callbacks_.onViewport && std::isfinite(v.x) && std::isfinite(v.y) &&
                std::isfinite(v.scale) && v.scale > 0 && std::isfinite(v.height) && v.height > 0 &&
                std::isfinite(v.contentHeight)) {
#ifdef __APPLE__
                if (nativeContainer_ && (v.x != lastViewport_.x || v.y != lastViewport_.y)) {
                    // A large pinned player covers the whole sampling edge.
                    // Ignore unrelated video elsewhere on the page. At
                    // zoom the mask is cached.
                    const bool covered = v.scale <= 1.005f && v.fixedTopMask == ~uint64_t{0} &&
                                         v.fixedHeaderHeight <= 0;
                    if (v.pinching || (covered && hasPlayableVideo()))
                        deferCaptureUntil_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
                }
                lastViewport_ = {v.x, v.y, v.scale, v.fixedHeaderHeight};
#endif
                callbacks_.onViewport(v);
            }
            return true;
        }
        if (name == "sx.nav_ready") {
            if (callbacks_.onNavigationReady) callbacks_.onNavigationReady();
            return true;
        }
        if (name == "sx.page_bg" && args->GetSize() >= 3) {
            auto channel = [&](int index) { return float(std::clamp(args->GetDouble(index),0.,1.)); };
            if (callbacks_.onPageBackground) callbacks_.onPageBackground(channel(0),channel(1),channel(2));
            return true;
        }
        if (name == "sx.fixed_header" && args->GetSize() >= 4) {
            const bool hasFixed = args->GetBool(0);
            auto channel = [&](int index) { return float(std::clamp(args->GetDouble(index), 0., 1.)); };
            const float a = args->GetSize() >= 5 ? channel(4) : 1.0f;
            const bool overlay = args->GetSize() >= 6 && args->GetBool(5);
            const bool fullWidthOpaque = args->GetSize() >= 7 && args->GetBool(6);
            const bool extendColor = args->GetSize() >= 8 && args->GetBool(7);
#if defined(__APPLE__)
            if (fullWidthOpaque) opaqueHeaderSince_ = std::chrono::steady_clock::now();
            else opaqueHeaderSince_.reset();
            if (std::exchange(stickyHeaderSnapshotSettled_, false) ||
                std::exchange(layerTreeBurstPaused_, false)) {
                layerTreeBurstCount_ = 0;
                layerTreeBurstWindowStart_ = {};
                documentLayer_.clear();
                syncLayerTree(browser);
            }
#endif
            if (callbacks_.onFixedHeaderColor) {
                callbacks_.onFixedHeaderColor(hasFixed, channel(1), channel(2), channel(3), a, overlay, fullWidthOpaque, extendColor);
            }
            return true;
        }
        if (name == "sx.edge_bg" && args->GetSize() >= 3) {
            const double r = args->GetDouble(0);
            const bool hasEdge = r >= 0.0;
            auto channel = [&](int index) { return float(std::clamp(args->GetDouble(index), 0., 1.)); };
            if (callbacks_.onEdgeContentColor) {
                callbacks_.onEdgeContentColor(hasEdge, hasEdge ? channel(0) : 0.f,
                                              hasEdge ? channel(1) : 0.f,
                                              hasEdge ? channel(2) : 0.f);
            }
            return true;
        }
        return false;
    }

    void OnPaint(CefRefPtr<CefBrowser> browser,
                 PaintElementType type,
                 const RectList& dirtyRects,
                 const void* buffer,
                 int width,
                 int height) override {
        if (mainLoadFailed_ || type != PET_VIEW || !buffer || width <= 0 || height <= 0) return;
        size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
        const float incomingStdDev = computeFrameStdDev(static_cast<const uint8_t*>(buffer), width, height);
        WebTab::FrameObserver frameObserver;
        bool rehideAfterSnapshot = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if ((navigationPendingCommit_ || holdDepartingFrame_) && !currentPixelsLocked().empty()) {
                const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - paintHoldStartedAt_).count();
                if (incomingStdDev <= 1.8f && elapsedMs < 2500) {
                    deferredBlankPixels_.resize(bytes);
                    std::memcpy(deferredBlankPixels_.data(), buffer, bytes);
                    deferredBlankW_ = width;
                    deferredBlankH_ = height;
                    return;
                }
                if (holdDepartingFrame_ || elapsedMs >= 2500) {
                    holdDepartingFrame_ = false;
                    navigationPendingCommit_ = false;
                    deferredBlankPixels_.clear();
                    deferredBlankW_ = 0;
                    deferredBlankH_ = 0;
                }
            }
            frameObserver = frameObserver_;
            pendingPixels_.resize(bytes);
            std::memcpy(pendingPixels_.data(), buffer, bytes);
            pendingW_ = width;
            pendingH_ = height;
            frameDirty_ = true;
            if (!pinchInteractionActive_.load() || !hasHeadingBandSample_) {
                lastFrameStdDev_ = incomingStdDev;
                int hy0 = std::max(0, static_cast<int>(height * 0.06));
                int hy1 = std::min(height, static_cast<int>(height * 0.16));
                int hx0 = std::max(0, static_cast<int>(width * 0.20));
                int hx1 = std::min(width, static_cast<int>(width * 0.80));
                double hSum = 0.0;
                float hMax = 0.0f, hMin = 255.0f;
                int hCnt = 0;
                const int stepY = std::max(2, (hy1 - hy0) / 72);
                const int stepX = std::max(2, (hx1 - hx0) / 192);
                for (int y = hy0; y < hy1; y += stepY) {
                    for (int x = hx0; x < hx1; x += stepX) {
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
            if (tempUnhiddenForSnapshot_ && !tabActive_) {
                ++tempSnapshotPaints_;
                const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - tempSnapshotStartedAt_).count();
                if (lastFrameStdDev_ > 2.0f) {
                    hasCapturedBackgroundFrame_ = true;
                    tempUnhiddenForSnapshot_ = false;
                    tempSnapshotPaints_ = 0;
                    rehideAfterSnapshot = true;
                } else if (tempSnapshotPaints_ >= 12 || elapsedMs >= 2500) {
                    tempUnhiddenForSnapshot_ = false;
                    tempSnapshotPaints_ = 0;
                    rehideAfterSnapshot = true;
                }
            } else if (tabActive_ && lastFrameStdDev_ > 2.0f) {
                hasCapturedBackgroundFrame_ = true;
            }
        }
        if (rehideAfterSnapshot && browser && browser->GetHost()) {
            browser->GetHost()->WasHidden(true);
        }
        if (frameObserver && !detached_.load(std::memory_order_acquire)) {
            frameObserver(static_cast<const uint8_t*>(buffer), width, height, nullptr);
        }
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onFrameReady) callbacks_.onFrameReady();
    }

#if defined(__APPLE__)
    void OnAcceleratedPaint(CefRefPtr<CefBrowser> browser,
                            PaintElementType type,
                            const RectList& dirtyRects,
                            const CefAcceleratedPaintInfo& info) override {
        if (mainLoadFailed_ || type != PET_VIEW || !info.shared_texture_io_surface) return;
        {
            const auto& cr = info.extra.content_rect;
            const auto& vr = info.extra.visible_rect;
            const auto& ss = info.extra.source_size;
            const bool hasExtra = (info.extra.size >= sizeof(cef_accelerated_paint_info_common_t) &&
                                   vr.width > 0 && vr.height > 0);
            const bool letterboxed = hasExtra && (
                (cr.width > 0 && cr.height > 0 &&
                 (cr.x > 0 || cr.y > 0 || cr.width < vr.width || cr.height < vr.height)) ||
                (ss.width > 0 && ss.height > 0 &&
                 (std::abs(ss.width - vr.width) > 2 || std::abs(ss.height - vr.height) > 2)));
            if (letterboxed) {
                std::lock_guard<std::mutex> lk(mu_);
                if (pendingSurface_ || !currentPixelsLocked().empty()) return;
            }
        }
        bool needStats = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            needStats = !hasCapturedBackgroundFrame_ || navigationPendingCommit_ ||
                        holdDepartingFrame_ || tempUnhiddenForSnapshot_ || !hasHeadingBandSample_;
        }
        const bool sampleBand = needStats && (!pinchInteractionActive_.load() || !hasHeadingBandSample_);
        CefSurfaceStats stats{};
        auto surface = surfacePool_.copyFromIOSurface(info.shared_texture_io_surface, sampleBand, stats, needStats);
        if (!surface || stats.width <= 0 || stats.height <= 0) return;
        WebTab::FrameObserver frameObserver;
        bool rehideAfterSnapshot = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if ((navigationPendingCommit_ || holdDepartingFrame_) && (!currentPixelsLocked().empty() || pendingSurface_)) {
                const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - paintHoldStartedAt_).count();
                if (stats.stdDev <= 1.8f && elapsedMs < 2500) {
                    deferredBlankSurface_ = std::move(surface);
                    deferredBlankPixels_.clear();
                    deferredBlankW_ = stats.width;
                    deferredBlankH_ = stats.height;
                    deferredBlankStdDev_ = stats.stdDev;
                    return;
                }
                if (holdDepartingFrame_ || elapsedMs >= 2500) {
                    holdDepartingFrame_ = false;
                    navigationPendingCommit_ = false;
                    deferredBlankPixels_.clear();
                    deferredBlankSurface_.reset();
                    deferredBlankW_ = 0;
                    deferredBlankH_ = 0;
                    deferredBlankStdDev_ = 0.0f;
                }
            }
            // CEF already reports accelerated damage in surface pixels.
            // Scaling again can miss changes to the page tint.
            int minDirtyPx = dirtyRects.empty() ? 0 : stats.height;
            for (const auto& dr : dirtyRects) {
                minDirtyPx = std::min(minDirtyPx, std::max(0, dr.y));
            }
            if (pendingW_ != stats.width || pendingH_ != stats.height) minDirtyPx = 0;
            pendingDirtyMinY_ = std::min(pendingDirtyMinY_, minDirtyPx);
            frameObserver = frameObserver_;
            pendingSurface_ = surface;
            pendingPixels_.clear();
            pendingW_ = stats.width;
            pendingH_ = stats.height;
            frameDirty_ = true;
            if (needStats) {
                lastFrameStdDev_ = stats.stdDev;
                if (stats.hasBand) {
                    headingBandMeanLum_ = stats.bandMean;
                    headingBandMaxLum_ = stats.bandMax;
                    headingBandMinLum_ = stats.bandMin;
                    hasHeadingBandSample_ = true;
                }
            }
            if (tempUnhiddenForSnapshot_ && !tabActive_) {
                ++tempSnapshotPaints_;
                const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - tempSnapshotStartedAt_).count();
                if (lastFrameStdDev_ > 2.0f) {
                    hasCapturedBackgroundFrame_ = true;
                    tempUnhiddenForSnapshot_ = false;
                    tempSnapshotPaints_ = 0;
                    rehideAfterSnapshot = true;
                } else if (tempSnapshotPaints_ >= 12 || elapsedMs >= 2500) {
                    tempUnhiddenForSnapshot_ = false;
                    tempSnapshotPaints_ = 0;
                    rehideAfterSnapshot = true;
                }
            } else if (tabActive_ && lastFrameStdDev_ > 2.0f) {
                hasCapturedBackgroundFrame_ = true;
            }
        }
        if (rehideAfterSnapshot && browser && browser->GetHost()) {
            browser->GetHost()->WasHidden(true);
        }
        if (frameObserver && !detached_.load(std::memory_order_acquire)) {
            frameObserver(nullptr, stats.width, stats.height, surface);
        }
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onFrameReady) callbacks_.onFrameReady();
    }
#endif

    // CefDisplayHandler
    void OnStatusMessage(CefRefPtr<CefBrowser>, const CefString& value) override {
        if (detached_.load(std::memory_order_acquire) || !callbacks_.onLinkHover) return;
        // Only show parsed destinations. Never expose userinfo, scripts,
        // data payloads or arbitrary status text in the browser chrome.
        CefURLParts parts;
        std::string url;
        if (!value.empty() && value.length() <= 65536 && CefParseURL(value, parts)) {
            const auto scheme = CefString(&parts.scheme).ToString();
            if (scheme == "https" || scheme == "http" || scheme == "ftp" || scheme == "file" ||
                scheme == "mailto" || scheme == "tel") {
                url = CefString(&parts.spec).ToString();
                if (parts.username.length || parts.password.length) {
                    const auto schemeEnd = url.find("://");
                    const auto hostStart = url.find('@', schemeEnd);
                    if (hostStart == std::string::npos) url.clear();
                    else url.erase(schemeEnd + 3, hostStart + 1 - (schemeEnd + 3));
                }
            }
        }
        callbacks_.onLinkHover(url);
    }

    void setFullscreenCursorObserver(std::function<void(int)> observer) {
        std::lock_guard<std::mutex> lk(mu_);
        fullscreenCursorObserver_ = std::move(observer);
    }

    bool OnCursorChange(CefRefPtr<CefBrowser> browser,
                        CefCursorHandle cursor,
                        cef_cursor_type_t type,
                        const CefCursorInfo& custom_cursor_info) override {
        (void)browser; (void)cursor; (void)custom_cursor_info;
        if (detached_.load(std::memory_order_acquire)) return false;
        std::function<void(int)> cursorObs;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cursorObs = fullscreenCursorObserver_;
#if defined(__APPLE__)
            // Keep the arrow over video controls in both fullscreen hosts.
            // The player still owns visibility (cursor: none).
            if (nativeFullscreen_ && fullscreenVideoSource_ && type != CT_NONE) type = CT_POINTER;
#endif
        }
        if (cursorObs) cursorObs(static_cast<int>(type));
        if (!callbacks_.onCursorChange) return bool(cursorObs);
        using CS = lg::CursorShape;
        CS shape = CS::Arrow;
        switch (type) {
            case CT_HAND:                                                   shape = CS::PointingHand; break;
            case CT_IBEAM:
            case CT_VERTICALTEXT:                                           shape = CS::IBeam; break;
            case CT_CROSS:                                                  shape = CS::Crosshair; break;
            case CT_GRAB:                                                   shape = CS::OpenHand; break;
            case CT_GRABBING:                                               shape = CS::ClosedHand; break;
            case CT_EASTRESIZE:
            case CT_WESTRESIZE:
            case CT_EASTWESTRESIZE:
            case CT_COLUMNRESIZE:                                           shape = CS::ResizeLeftRight; break;
            case CT_NORTHRESIZE:
            case CT_SOUTHRESIZE:
            case CT_NORTHSOUTHRESIZE:
            case CT_ROWRESIZE:                                              shape = CS::ResizeUpDown; break;
            case CT_NOTALLOWED:
            case CT_NODROP:                                                 shape = CS::NotAllowed; break;
            default:                                                        shape = CS::Arrow; break;
        }
        callbacks_.onCursorChange(shape);
        return true;
    }

    void OnTitleChange(CefRefPtr<CefBrowser> browser, const CefString& title) override {
        // A rejected protocol navigation can report the callback URL as its title.
        if (mainLoadFailed_ && !appLinkScheme(title.ToString()).empty()) return;
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onTitleChange) callbacks_.onTitleChange(title.ToString());
    }

    void OnFaviconURLChange(CefRefPtr<CefBrowser> browser, const std::vector<CefString>& icon_urls) override {
        const auto generation = ++faviconGeneration_;
        if (!callbacks_.onFavicon || icon_urls.empty() || currentHost_.empty()) return;
        // Prefer crisp transparent tab icons (`.svg`, standard `icon`/`favicon` PNG/ICO)
        // ahead of opaque `apple-touch-icon` / `mask-icon` blobs.
        std::vector<CefString> ranked = icon_urls;
        auto scoreIconURL = [](const CefString& cefUrl) -> int {
          std::string u = cefUrl.ToString();
          for (char& ch : u) {
            if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
          }
          // Ignore cache busters and unrelated numbers in a CDN token.
          u.resize(std::min(u.size(), u.find_first_of("?#")));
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
              u.find("64x64") != std::string::npos) {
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

        CefRefPtr<SafariumCefClient> self(this);
        CefRefPtr<FaviconDownload> download = new FaviconDownload(browser, std::move(ranked),
            [self, generation](const std::vector<uint8_t>& bytes) {
                if (generation == self->faviconGeneration_ && !self->detached_ && self->callbacks_.onFavicon)
                    self->callbacks_.onFavicon(self->currentHost_, bytes);
            });
        download->next();
    }

    bool terminateUnresponsiveRenderer() {
        if (detached_.load(std::memory_order_acquire) || !unresponsiveCallback_) return false;
        auto callback = unresponsiveCallback_;
        unresponsiveCallback_ = nullptr;
        userTerminatedRenderer_ = true;
        callback->Terminate();
        return true;
    }

    void OnAddressChange(CefRefPtr<CefBrowser> browser,
                         CefRefPtr<CefFrame> frame,
                         const CefString& url) override {
        if (!isPrimaryMainFrame(browser, frame)) return;
        std::string u = url.ToString();
        if (u.starts_with("chrome-error:")) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            const bool urlChanged = (u != lastMainAddress_);
            lastMainAddress_ = u;
            if (urlChanged && !mainFrameLoading_ && (!browser || !browser->IsLoading())) {
                pendingMainFrameNavigation_ = false;
                pendingMainFrameUrl_.clear();
                pendingMainFrameBrowserInitiated_ = false;
            }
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
        (void)browser;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!mainFrameLoading_ && !pendingMainFrameNavigation_ && !reportedMainLoading_) return;
        }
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

    void prepareExitNativeFullscreen(bool applyImmediately) {
#if defined(__APPLE__)
        uintptr_t container = 0;
        int w = 1, h = 1;
        int effectiveInset = 0;
        bool wasFullscreen = false;
        CefRefPtr<CefBrowser> browser;
        {
            std::lock_guard<std::mutex> lk(mu_);
            container = nativeContainer_;
            wasFullscreen = nativeFullscreen_;
            if (wasFullscreen) {
                nativeFullscreen_ = false;
                w = widthPt_;
                h = heightPt_;
                effectiveInset = effectiveTopInsetLocked();
                browser = browser_;
            }
        }
        if (!container || !applyImmediately) return;
        setMacNativeTabFullscreenInsetSuppressed(container, false);
        if (wasFullscreen) {
            resizeMacNativeTabContainer(container, w, h + effectiveInset);
            pushNativeTopContentInset(browser);
        }
#else
        (void)applyImmediately;
#endif
    }

    void OnFullscreenModeChange(CefRefPtr<CefBrowser> browser, bool fullscreen) override {
#if defined(__APPLE__)
        bool active = false;
        bool wasOccluded = false;
        bool enteringVideo = false;
        uintptr_t container = 0;
        int w = 1, h = 1;
        int effectiveInset = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            nativeFullscreen_ = fullscreen;
            if (!fullscreen) fullscreenVideoSource_ = false;
            enteringVideo = fullscreen && fullscreenVideoSource_;
            active = tabActive_;
            wasOccluded = hostWindowOccluded_;
            container = nativeContainer_;
            w = widthPt_;
            h = heightPt_;
            effectiveInset = effectiveTopInsetLocked();
        }
        // An in-window transition can keep the cursor from the fullscreen button
        // until the pointer moves to an element with a different CSS cursor.
        if (enteringVideo && callbacks_.onCursorChange) callbacks_.onCursorChange(lg::CursorShape::Arrow);
        if (container) {
            setMacNativeTabFullscreenInsetSuppressed(container, fullscreen);
            resizeMacNativeTabContainer(container, w, h + effectiveInset);
            if (browser && browser->GetHost()) {
                browser->GetHost()->NotifyScreenInfoChanged();
                browser->GetHost()->WasResized();
                if (fullscreen && wasOccluded) {
                    browser->GetHost()->WasHidden(false);
                }
            }
            pushNativeTopContentInset(browser);
        }
        watchNativePaints(browser, active);
#endif
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onFullscreenChange) callbacks_.onFullscreenChange(fullscreen);
    }

    static std::string stripMenuMnemonics(std::string s) {
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '&') {
                if (i + 1 < s.size() && s[i + 1] == '&') { out.push_back('&'); ++i; }
                continue;
            }
            out.push_back(s[i]);
        }
        return out;
    }

    static bool isCustomExtensionCommandId(int cmdId) {
        // CEF custom/user menu IDs (26500..28500) + Chromium IDC_EXTENSIONS_CONTEXT_CUSTOM_FIRST..LAST (49000..49999).
        return (cmdId >= MENU_ID_CUSTOM_FIRST && cmdId <= MENU_ID_USER_LAST) ||
               (cmdId >= 49000 && cmdId <= 49999);
    }

    static std::vector<WebCustomMenuItem> extractCustomMenuTree(CefRefPtr<CefMenuModel> m, int depth = 0) {
        std::vector<WebCustomMenuItem> items;
        if (!m || depth > 5) return items;
        const size_t n = m->GetCount();
        for (size_t i = 0; i < n; ++i) {
            if (!m->IsVisibleAt(i)) continue;
            const auto type = m->GetTypeAt(i);
            const int cmdId = m->GetCommandIdAt(i);
            if (type == MENUITEMTYPE_SEPARATOR) {
                if (depth > 0 && !items.empty() && !items.back().separator) {
                    WebCustomMenuItem sep;
                    sep.separator = true;
                    items.push_back(std::move(sep));
                }
                continue;
            }
            if (type == MENUITEMTYPE_SUBMENU) {
                auto kids = extractCustomMenuTree(m->GetSubMenuAt(i), depth + 1);
                while (!kids.empty() && kids.back().separator) kids.pop_back();
                if (!kids.empty() || isCustomExtensionCommandId(cmdId)) {
                    WebCustomMenuItem sub;
                    sub.commandId = cmdId;
                    sub.label = stripMenuMnemonics(m->GetLabelAt(i).ToString());
                    sub.enabled = m->IsEnabledAt(i);
                    sub.children = std::move(kids);
                    if (!sub.label.empty() && !sub.children.empty())
                        items.push_back(std::move(sub));
                }
                continue;
            }
            if (depth > 0 || isCustomExtensionCommandId(cmdId)) {
                if (depth == 0 && !isCustomExtensionCommandId(cmdId)) continue;
                WebCustomMenuItem it;
                it.commandId = cmdId;
                it.label = stripMenuMnemonics(m->GetLabelAt(i).ToString());
                it.enabled = m->IsEnabledAt(i);
                it.checked = (type == MENUITEMTYPE_CHECK || type == MENUITEMTYPE_RADIO) && m->IsCheckedAt(i);
                if (!it.label.empty()) items.push_back(std::move(it));
            }
        }
        while (!items.empty() && items.back().separator) items.pop_back();
        return items;
    }

    static WebContextMenuParams buildContextMenuParams(CefRefPtr<CefBrowser> browser,
                                                       CefRefPtr<CefFrame> frame,
                                                       CefRefPtr<CefContextMenuParams> params) {
        WebContextMenuParams out;
        if (!params) return out;
        out.x = params->GetXCoord();
        out.y = params->GetYCoord();
        out.pageUrl = params->GetPageUrl().ToString();
        out.frameUrl = params->GetFrameUrl().ToString();
        out.linkUrl = params->GetLinkUrl().ToString();
        out.sourceUrl = params->GetSourceUrl().ToString();
        out.selectionText = params->GetSelectionText().ToString();
        out.isEditable = params->IsEditable();
        out.isSubframe = frame && !frame->IsMain();
        out.mediaStateFlags = static_cast<uint32_t>(params->GetMediaStateFlags());
        out.editStateFlags = static_cast<uint32_t>(params->GetEditStateFlags());
        switch (params->GetMediaType()) {
            case CM_MEDIATYPE_IMAGE:  out.mediaType = WebMediaType::Image; break;
            case CM_MEDIATYPE_VIDEO:  out.mediaType = WebMediaType::Video; break;
            case CM_MEDIATYPE_AUDIO:  out.mediaType = WebMediaType::Audio; break;
            case CM_MEDIATYPE_CANVAS: out.mediaType = WebMediaType::Canvas; break;
            case CM_MEDIATYPE_FILE:   out.mediaType = WebMediaType::File; break;
            case CM_MEDIATYPE_PLUGIN: out.mediaType = WebMediaType::Plugin; break;
            default:                  out.mediaType = WebMediaType::None; break;
        }
        if (browser) {
            out.canGoBack = browser->CanGoBack();
            out.canGoForward = browser->CanGoForward();
        }
        return out;
    }

#if defined(__APPLE__)
    static std::vector<WebCustomMenuItem> extractFullMenuTree(CefRefPtr<CefMenuModel> m, int depth = 0) {
        std::vector<WebCustomMenuItem> items;
        if (!m || depth > 6) return items;
        const size_t n = m->GetCount();
        for (size_t i = 0; i < n; ++i) {
            if (!m->IsVisibleAt(i)) continue;
            const auto type = m->GetTypeAt(i);
            const int cmdId = m->GetCommandIdAt(i);
            if (type == MENUITEMTYPE_SEPARATOR) {
                WebCustomMenuItem sep;
                sep.separator = true;
                sep.isNative = true;
                items.push_back(std::move(sep));
                continue;
            }
            WebCustomMenuItem it;
            it.isNative = true;
            it.commandId = cmdId;
            it.label = stripMenuMnemonics(m->GetLabelAt(i).ToString());
            it.enabled = m->IsEnabledAt(i);
            it.checked = (type == MENUITEMTYPE_CHECK || type == MENUITEMTYPE_RADIO) && m->IsCheckedAt(i);
            it.isRadio = (type == MENUITEMTYPE_RADIO);
            it.groupId = m->GetGroupIdAt(i);
            if (type == MENUITEMTYPE_SUBMENU) {
                it.children = extractFullMenuTree(m->GetSubMenuAt(i), depth + 1);
            }
            items.push_back(std::move(it));
        }
        return items;
    }

    static void dumpMenuTree(const std::vector<WebCustomMenuItem>& items, int indent = 0) {
        for (const auto& it : items) {
            for (int k = 0; k < indent; ++k) std::fprintf(stderr, "  ");
            if (it.separator) {
                std::fprintf(stderr, "---\n");
            } else {
                std::fprintf(stderr, "[%s id=%d en=%d chk=%d] %s\n",
                             it.isNative ? "native" : "custom", it.commandId,
                             it.enabled ? 1 : 0, it.checked ? 1 : 0, it.label.c_str());
                if (!it.children.empty()) dumpMenuTree(it.children, indent + 1);
            }
        }
    }

    static int encodeMenuCommandId(const WebCustomMenuItem& item) {
        if (item.isNative) return item.commandId;
        return MENU_ID_USER_FIRST + item.commandId;
    }

    static void appendMenuTree(CefRefPtr<CefMenuModel> target, const std::vector<WebCustomMenuItem>& items, int& nextSubId) {
        if (!target) return;
        for (const auto& it : items) {
            if (it.separator) {
                target->AddSeparator();
                continue;
            }
            const int cid = (!it.children.empty() && !it.isNative && it.commandId == 0)
                ? nextSubId++
                : encodeMenuCommandId(it);
            if (!it.children.empty()) {
                CefRefPtr<CefMenuModel> sub = target->AddSubMenu(cid, it.label);
                target->SetEnabledAt(target->GetCount() - 1, it.enabled);
                appendMenuTree(sub, it.children, nextSubId);
            } else if (it.isRadio) {
                target->AddRadioItem(cid, it.label, it.groupId);
                const size_t idx = target->GetCount() - 1;
                target->SetEnabledAt(idx, it.enabled);
                target->SetCheckedAt(idx, it.checked);
            } else if (it.checked) {
                target->AddCheckItem(cid, it.label);
                const size_t idx = target->GetCount() - 1;
                target->SetEnabledAt(idx, it.enabled);
                target->SetCheckedAt(idx, true);
            } else {
                target->AddItem(cid, it.label);
                target->SetEnabledAt(target->GetCount() - 1, it.enabled);
            }
        }
    }

    static void applyNativeMenuModel(CefRefPtr<CefMenuModel> model, const std::vector<WebCustomMenuItem>& desired) {
        if (!model) return;
        std::unordered_set<int> keepNativeIds;
        for (const auto& it : desired) {
            if (!it.separator && it.isNative && it.commandId > 0) keepNativeIds.insert(it.commandId);
        }
        // Remove all unwanted Chromium items while keeping wanted live native submenus
        // (such as live extension submenus with icons & multi-level delegates, and native
        // macOS Spelling/Substitutions/Speech/Writing Direction submenus) intact in place.
        for (size_t i = model->GetCount(); i > 0; --i) {
            const size_t idx = i - 1;
            const auto type = model->GetTypeAt(idx);
            const int cid = model->GetCommandIdAt(idx);
            if (type == MENUITEMTYPE_SEPARATOR || !keepNativeIds.contains(cid)) {
                model->RemoveAt(idx);
            }
        }

        size_t pos = 0;
        int nextSubId = MENU_ID_USER_LAST - 150;
        bool lastWasSep = true;
        for (const auto& it : desired) {
            if (it.separator) {
                if (!lastWasSep) {
                    model->InsertSeparatorAt(pos++);
                    lastWasSep = true;
                }
                continue;
            }
            if (it.isNative) {
                // Find the preserved live native entry at or after pos.
                int found = -1;
                for (size_t k = pos; k < model->GetCount(); ++k) {
                    if (model->GetCommandIdAt(k) == it.commandId) { found = static_cast<int>(k); break; }
                }
                if (found == static_cast<int>(pos)) {
                    if (!it.label.empty() && stripMenuMnemonics(model->GetLabelAt(pos).ToString()) != it.label) {
                        model->SetLabelAt(pos, it.label);
                    }
                    ++pos;
                    lastWasSep = false;
                    continue;
                }
                // Fallback if ordering differed: insert copy at pos and remove duplicate later entry.
                if (found > static_cast<int>(pos)) {
                    if (!it.children.empty()) {
                        CefRefPtr<CefMenuModel> sub = model->InsertSubMenuAt(pos, it.commandId, it.label);
                        model->SetEnabledAt(pos, it.enabled);
                        appendMenuTree(sub, it.children, nextSubId);
                    } else if (it.isRadio) {
                        model->InsertRadioItemAt(pos, it.commandId, it.label, it.groupId);
                        model->SetEnabledAt(pos, it.enabled);
                        model->SetCheckedAt(pos, it.checked);
                    } else if (it.checked) {
                        model->InsertCheckItemAt(pos, it.commandId, it.label);
                        model->SetEnabledAt(pos, it.enabled);
                        model->SetCheckedAt(pos, true);
                    } else {
                        model->InsertItemAt(pos, it.commandId, it.label);
                        model->SetEnabledAt(pos, it.enabled);
                    }
                    model->RemoveAt(static_cast<size_t>(found + 1));
                    ++pos;
                    lastWasSep = false;
                }
                continue;
            }
            const int cid = (!it.children.empty() && it.commandId == 0)
                ? nextSubId++
                : encodeMenuCommandId(it);
            if (!it.children.empty()) {
                CefRefPtr<CefMenuModel> sub = model->InsertSubMenuAt(pos, cid, it.label);
                model->SetEnabledAt(pos, it.enabled);
                appendMenuTree(sub, it.children, nextSubId);
            } else if (it.checked) {
                model->InsertCheckItemAt(pos, cid, it.label);
                model->SetEnabledAt(pos, it.enabled);
                model->SetCheckedAt(pos, true);
            } else {
                model->InsertItemAt(pos, cid, it.label);
                model->SetEnabledAt(pos, it.enabled);
            }
            ++pos;
            lastWasSep = false;
        }
        // Trim any trailing separators or leftover items beyond pos.
        while (model->GetCount() > pos) model->RemoveAt(model->GetCount() - 1);
        while (model->GetCount() > 0 && model->GetTypeAt(model->GetCount() - 1) == MENUITEMTYPE_SEPARATOR) {
            model->RemoveAt(model->GetCount() - 1);
        }
    }
#endif

    // CefContextMenuHandler
    void OnBeforeContextMenu(CefRefPtr<CefBrowser> browser,
                             CefRefPtr<CefFrame> frame,
                             CefRefPtr<CefContextMenuParams> params,
                             CefRefPtr<CefMenuModel> model) override {
#if defined(__APPLE__)
        if (!nativeContainer_ || detached_.load(std::memory_order_acquire) ||
            !callbacks_.onBuildNativeContextMenu || !params || !model) {
            return;
        }
        const bool debug = std::getenv("SAFARIUM_CONTEXT_MENU_DEBUG") != nullptr;
        auto out = buildContextMenuParams(browser, frame, params);
        auto chromiumItems = extractFullMenuTree(model);
        if (debug) {
            std::fprintf(stderr, "[ContextMenu] Incoming Chromium model (editable=%d sel=%zu link=%d):\n",
                         out.isEditable ? 1 : 0, out.selectionText.size(), !out.linkUrl.empty() ? 1 : 0);
            dumpMenuTree(chromiumItems, 1);
        }
        std::vector<WebCustomMenuItem> desired;
        if (callbacks_.onBuildNativeContextMenu(out, chromiumItems, desired)) {
            applyNativeMenuModel(model, desired);
            if (debug) {
                std::fprintf(stderr, "[ContextMenu] Final native CefMenuModel:\n");
                dumpMenuTree(extractFullMenuTree(model), 1);
            }
        }
#else
        (void)browser; (void)frame; (void)params; (void)model;
#endif
    }

    bool RunContextMenu(CefRefPtr<CefBrowser> browser,
                        CefRefPtr<CefFrame> frame,
                        CefRefPtr<CefContextMenuParams> params,
                        CefRefPtr<CefMenuModel> model,
                        CefRefPtr<CefRunContextMenuCallback> callback) override {
#if defined(__APPLE__)
        if (nativeContainer_ && !detached_.load(std::memory_order_acquire) &&
            callbacks_.onBuildNativeContextMenu) {
            // Return false so Chromium's RenderViewContextMenuMacCocoa presents a real
            // native macOS NSMenu (with reliable multi-level submenus and AppKit services).
            return false;
        }
#endif
        CefRefPtr<CefRunContextMenuCallback> prevCb;
        {
            std::lock_guard<std::mutex> lk(mu_);
            prevCb.swap(pendingContextMenu_);
        }
        if (prevCb) prevCb->Cancel();
        if (detached_.load(std::memory_order_acquire) || !callbacks_.onContextMenu || !params) {
            if (callback) callback->Cancel();
            return true;
        }
        WebContextMenuParams out = buildContextMenuParams(browser, frame, params);
        out.customItems = extractCustomMenuTree(model);
        if (!out.customItems.empty() && callback) {
            std::lock_guard<std::mutex> lk(mu_);
            pendingContextMenu_ = callback;
        } else if (callback) {
            callback->Cancel();
        }
        callbacks_.onContextMenu(out);
        return true;
    }

    bool OnContextMenuCommand(CefRefPtr<CefBrowser> browser,
                              CefRefPtr<CefFrame> frame,
                              CefRefPtr<CefContextMenuParams> params,
                              int command_id,
                              EventFlags event_flags) override {
        (void)browser; (void)frame; (void)params; (void)event_flags;
#if defined(__APPLE__)
        if (nativeContainer_ && !detached_.load(std::memory_order_acquire) &&
            callbacks_.onNativeContextMenuAction &&
            command_id >= MENU_ID_USER_FIRST && command_id <= MENU_ID_USER_LAST) {
            callbacks_.onNativeContextMenuAction(command_id - MENU_ID_USER_FIRST);
            return true;
        }
#endif
        return false;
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
        bool occupied;
        {
            std::lock_guard<std::mutex> lk(mu_);
            occupied = bool(pendingJsDialog_);
            if (!occupied) pendingJsDialog_ = callback;
        }
        if (occupied) { if (callback) callback->Continue(false, ""); return true; }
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

    bool OnBeforeUnloadDialog(CefRefPtr<CefBrowser> browser, const CefString& message,
                              bool isReload, CefRefPtr<CefJSDialogCallback> callback) override {
        if (detached_.load(std::memory_order_acquire) || !callbacks_.onJsDialog) {
            if (callback) callback->Continue(false, "");
            return true;
        }
        bool occupied;
        {
            std::lock_guard<std::mutex> lk(mu_);
            occupied = bool(pendingJsDialog_);
            if (!occupied) pendingJsDialog_ = callback;
        }
        if (occupied) { if (callback) callback->Continue(false, ""); return true; }
        WebJsDialogRequest request;
        request.type = WebJsDialogType::BeforeUnload;
        request.message = message.ToString();
        request.isReload = isReload;
        if (auto frame = browser->GetMainFrame()) request.originUrl = frame->GetURL().ToString();
        if (auto entry = browser->GetHost()->GetVisibleNavigationEntry()) request.pageTitle = entry->GetTitle().ToString();
        callbacks_.onJsDialog(request);
        return true;
    }

    void OnResetDialogState(CefRefPtr<CefBrowser>) override {
        CefRefPtr<CefJSDialogCallback> pending;
        {
            std::lock_guard<std::mutex> lk(mu_);
            pending.swap(pendingJsDialog_);
        }
        if (pending) {
            if (callbacks_.onJsDialogReset) callbacks_.onJsDialogReset();
            pending->Continue(false, "");
        }
    }

    bool OnRequestMediaAccessPermission(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, const CefString& origin,
                                        uint32_t requested, CefRefPtr<CefMediaAccessCallback> callback) override {
        if (!callback) return false;
        if (detached_.load() || callbacks_.backgroundCheck) { callback->Cancel(); return true; }
        const auto host = BrowserSettingsStore::normalizeHost(BrowserSettingsStore::extractHost(origin.ToString()));
        const auto settings = permissionSettings(host);
        uint32_t allowed = 0, ask = 0;
        const auto check = [&](uint32_t bit, const std::string& policy) {
            if (!(requested & bit)) return;
            if (policy == "Allow") allowed |= bit;
            else if (policy != "Deny") ask |= bit;
        };
        check(CEF_MEDIA_PERMISSION_DEVICE_VIDEO_CAPTURE, settings.camera);
        check(CEF_MEDIA_PERMISSION_DEVICE_AUDIO_CAPTURE, settings.microphone);
        check(CEF_MEDIA_PERMISSION_DESKTOP_VIDEO_CAPTURE, settings.screenSharing);
        check(CEF_MEDIA_PERMISSION_DESKTOP_AUDIO_CAPTURE, settings.screenSharing);
        auto reply = [callback, allowed, ask](bool accepted) {
            const auto grant = allowed | (accepted ? ask : 0);
            if (grant) callback->Continue(grant); else callback->Cancel();
        };
        if (!ask) { reply(false); return true; }
        requestPermission(true, std::nullopt, host, ask, std::move(reply));
        return true;
    }

    bool OnShowPermissionPrompt(CefRefPtr<CefBrowser>, uint64_t prompt, const CefString& origin,
                                uint32_t requested, CefRefPtr<CefPermissionPromptCallback> callback) override {
        if (!callback) return false;
        if (detached_.load() || callbacks_.backgroundCheck) { callback->Continue(CEF_PERMISSION_RESULT_DENY); return true; }
        const auto host = BrowserSettingsStore::normalizeHost(BrowserSettingsStore::extractHost(origin.ToString()));
        const auto settings = permissionSettings(host);
        constexpr uint32_t automatic = CEF_PERMISSION_TYPE_DISK_QUOTA | CEF_PERMISSION_TYPE_POINTER_LOCK |
            CEF_PERMISSION_TYPE_KEYBOARD_LOCK | CEF_PERMISSION_TYPE_PROTECTED_MEDIA_IDENTIFIER;
        bool denied = false;
        uint32_t ask = requested & ~automatic;
        const auto check = [&](uint32_t bit, const std::string& policy) {
            if (!(requested & bit)) return;
            if (policy == "Deny") denied = true;
            else if (policy == "Allow") ask &= ~bit;
        };
        check(CEF_PERMISSION_TYPE_CAMERA_STREAM, settings.camera);
        check(CEF_PERMISSION_TYPE_MIC_STREAM, settings.microphone);
        check(CEF_PERMISSION_TYPE_GEOLOCATION, settings.location);
        check(CEF_PERMISSION_TYPE_NOTIFICATIONS, settings.notifications);
        check(CEF_PERMISSION_TYPE_MULTIPLE_DOWNLOADS, settings.downloads);
        auto reply = [callback](bool accepted) {
            callback->Continue(accepted ? CEF_PERMISSION_RESULT_ACCEPT : CEF_PERMISSION_RESULT_DENY);
        };
        if (denied || !ask) { reply(!denied); return true; }
        if (ask == CEF_PERMISSION_TYPE_MULTIPLE_DOWNLOADS && callbacks_.onDownloadPermissionRequest) {
            callbacks_.onDownloadPermissionRequest(host, std::move(reply));
            return true;
        }
        requestPermission(false, prompt, host, requested & ~automatic, std::move(reply));
        return true;
    }

    void OnDismissPermissionPrompt(CefRefPtr<CefBrowser>, uint64_t prompt,
                                   cef_permission_request_result_t) override {
        auto found = std::find_if(permissionRequests_.begin(), permissionRequests_.end(), [&](const auto& pair) {
            return pair.second.prompt == prompt;
        });
        if (found == permissionRequests_.end()) return;
        const auto id = found->first;
        *found->second.respond = {};
        permissionRequests_.erase(found);
        if (callbacks_.onPermissionDismiss) callbacks_.onPermissionDismiss(id);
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
        bool occupied;
        {
            std::lock_guard<std::mutex> lk(mu_);
            occupied = bool(pendingFileDialog_);
            if (!occupied) pendingFileDialog_ = callback;
        }
        if (occupied) { if (callback) callback->Cancel(); return true; }
        WebFileDialogRequest req;
        req.title = title.ToString();
        req.defaultFilePath = default_file_path.ToString();
        req.multiple = (mode == FILE_DIALOG_OPEN_MULTIPLE);
        if (mode == FILE_DIALOG_OPEN_FOLDER) req.mode = WebFileDialogRequest::Mode::OpenFolders;
        else if (mode == FILE_DIALOG_SAVE) req.mode = WebFileDialogRequest::Mode::SaveFile;
        for (size_t i = 0; i < accept_filters.size(); ++i) {
            auto text = i < accept_extensions.size() ? accept_extensions[i].ToString() : std::string{};
            if (text.empty() && accept_filters[i].ToString().starts_with('.')) text = accept_filters[i].ToString();
            std::vector<std::string> extensions;
            for (size_t start = 0; start < text.size();) {
                auto end = text.find(';', start);
                auto ext = text.substr(start, end - start);
                if (ext.starts_with('.')) ext.erase(0, 1);
                if (!ext.empty() && ext.find_first_of("*/\\?") == std::string::npos) extensions.push_back(std::move(ext));
                if (end == std::string::npos) break;
                start = end + 1;
            }
            if (!extensions.empty()) {
                auto label = i < accept_descriptions.size() ? accept_descriptions[i].ToString() : "";
                if (label.empty()) label = accept_filters[i].ToString();
                req.filters.emplace_back(std::move(label), std::move(extensions));
            }
        }
        callbacks_.onFileDialog(req);
        return true;
    }

    // CefLoadHandler
    void OnLoadStart(CefRefPtr<CefBrowser> browser,
                     CefRefPtr<CefFrame> frame,
                     TransitionType transition_type) override {
        if (!frame) return;
        if (browser) {
            bool deferMedia = shouldDeferBackgroundMedia();
            auto mediaMsg = CefProcessMessage::Create("sx.bg_media_gate");
            mediaMsg->GetArgumentList()->SetBool(0, deferMedia);
            frame->SendProcessMessage(PID_RENDERER, mediaMsg);
        }
        if (!isPrimaryMainFrame(browser, frame)) return;
#if defined(__APPLE__)
        {
            std::lock_guard<std::mutex> lk(mu_);
            ++nativePageRevision_;
            fullscreenVideoSource_ = false;
            lastViewport_ = {};
            opaqueHeaderSince_.reset();
            stickyHeaderSnapshotSettled_ = false;
            layerTreeBurstPaused_ = false;
            layerTreeBurstCount_ = 0;
            layerTreeBurstWindowStart_ = {};
            nativeReloadBoundary_ = nativeContainer_ &&
                (transition_type & (TT_SOURCE_MASK | TT_FORWARD_BACK_FLAG)) == TT_RELOAD;
            // A queued paint of the departing page must not count as the
            // first paint of this document when the app consumes it.
            if (nativeContainer_) frameDirty_ = false;
        }
        lastPaintBurstAt_ = std::chrono::steady_clock::now();
        steadyPaintCooldownMs_ = 1500;
        if (nativeContainer_) {
            pushNativeTopContentInset(browser);
            bool isActive = true;
            {
                std::lock_guard<std::mutex> lk(mu_);
                isActive = tabActive_;
            }
            if (!isActive) notifyMacNativeTabHidden(nativeContainer_);
            else syncMacNativeTabWebFocus(nativeContainer_);
        }
        // A navigation can switch renderer processes and restart layer IDs.
        if (watchNativePaints_) {
            watchNativePaints(browser, false);
            watchNativePaints(browser, true);
        }
#endif
        cancelPermissionRequests();
        const auto url = frame->GetURL().ToString();
        if (url.starts_with("chrome-error:")) return;
        if (youtube::rememberTheaterMode(url, private_))
            frame->ExecuteJavaScript(youtube::theaterModeScript, frame->GetURL(), 0);
        mainLoadFailed_ = false;
        if (!audibleFrames_.empty()) {
            audibleFrames_.clear();
            if (!detached_.load() && callbacks_.onAudioStateChange) callbacks_.onAudioStateChange(false);
        }
        bool hadVideo = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            hadVideo = !pipVideoFrames_.empty();
            pipVideoFrames_.clear();
            activePipFrameId_.clear();
        }
        if (hadVideo && !detached_.load() && callbacks_.onHasVideoChange) callbacks_.onHasVideoChange(false);
        bool dark = false;
        bool promoteLoading = false;
        bool back = false, fwd = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            pendingMainFrameNavigation_ = false;
            pendingMainFrameUrl_.clear();
            pendingMainFrameBrowserInitiated_ = false;
            mainFrameLoading_ = true;
            if (!reportedMainLoading_) {
                reportedMainLoading_ = true;
                promoteLoading = true;
                if (browser) {
                    lastCanGoBack_ = browser->CanGoBack();
                    lastCanGoForward_ = browser->CanGoForward();
                }
                back = lastCanGoBack_;
                fwd = lastCanGoForward_;
            }
            dark = darkMode_;
            hasCapturedBackgroundFrame_ = false;
            navigationPendingCommit_ = false;
            editableFocused_.store(false, std::memory_order_release);
            lastEditableBlur_ = {};
            if ((!currentPixelsLocked().empty() || pendingSurface_) && lastFrameStdDev_ > 1.8f) {
                holdDepartingFrame_ = true;
                paintHoldStartedAt_ = std::chrono::steady_clock::now();
                deferredBlankPixels_.clear();
                deferredBlankSurface_.reset();
                deferredBlankW_ = 0;
                deferredBlankH_ = 0;
                deferredBlankStdDev_ = 0.0f;
            }
        }
        if (browser) applyColorScheme(browser, dark);
        if (!detached_.load(std::memory_order_acquire)) {
            if (promoteLoading && callbacks_.onLoadingStateChange) {
                callbacks_.onLoadingStateChange(true, back, fwd);
            }
            if (callbacks_.onLoadStart) {
                callbacks_.onLoadStart(url);
            }
        }
    }

    void OnLoadEnd(CefRefPtr<CefBrowser> browser,
                   CefRefPtr<CefFrame> frame,
                   int httpStatusCode) override {
        if (frame && !frame->IsMain() && !detached_.load(std::memory_order_acquire)) {
            const std::string subUrl = frame->GetURL().ToString();
            if (subUrl.starts_with("http://") || subUrl.starts_with("https://") ||
                subUrl.starts_with("file://") || subUrl.starts_with("blob:") ||
                subUrl.starts_with("data:")) {
                frame->ExecuteJavaScript("void 0;", frame->GetURL(), 0);
            }
            return;
        }
        if (!isPrimaryMainFrame(browser, frame) || mainLoadFailed_ || frame->GetURL().ToString().starts_with("chrome-error:")) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            pendingMainFrameNavigation_ = false;
            pendingMainFrameUrl_.clear();
            pendingMainFrameBrowserInitiated_ = false;
            mainFrameLoading_ = false;
        }
        const auto url = frame->GetURL().ToString();
        if (url.starts_with("https://") && pendingHttpsUpgrade_) {
            std::string upgradedHost;
            std::shared_ptr<RequestPrivacy> snap;
            {
                std::lock_guard lock(pendingHttpsUpgrade_->mutex);
                const std::string committedHost = sx::privacy::NormalizeHost(sx::privacy::ExtractHostFromURL(url));
                if (pendingHttpsUpgrade_->active &&
                    (pendingHttpsUpgrade_->host == committedHost || pendingHttpsUpgrade_->upgradedHttpsUrl == url)) {
                    upgradedHost = pendingHttpsUpgrade_->host.empty() ? committedHost : pendingHttpsUpgrade_->host;
                    snap = pendingHttpsUpgrade_->snapshot;
                    pendingHttpsUpgrade_->active = false;
                }
            }
            if (!upgradedHost.empty()) {
                if (snap) {
                    std::lock_guard lock(snap->mutex);
                    snap->page.upgraded = true;
                }
                if (!private_) {
                    auto& cfg = engineConfig();
                    PrivacyEngine* pe = nullptr;
                    bool report = false;
                    {
                        std::lock_guard lock(cfg.mu);
                        pe = cfg.privacy;
                        report = cfg.settings.enablePrivacyReport;
                    }
                    if (report && pe)
                        pe->recordEvent("httpsUpgraded", upgradedHost, "", "httpsUpgrade", "http->https");
                }
            }
        }
        if (url.starts_with("devtools://")) {
            // Apply Safari Web Inspector theme (verbatim from BrowserCore/src/SXDevToolsTheme.h).
            frame->ExecuteJavaScript(kSXDevToolsThemeJS, frame->GetURL(), 0);
        } else if (url.starts_with("http://") || url.starts_with("https://")) {
            SiteSettings site;
            bool explicitPolicy;
            bool tabHighlightsAll = false;
            {
                auto& cfg = engineConfig();
                std::lock_guard lock(cfg.mu);
                site = cfg.settings.siteSettingsForHost(url);
                explicitPolicy = (site.configuredPolicies | cfg.settings.defaultSite.configuredPolicies) &
                    websitePolicyBit(WebsitePolicy::AutoPlay);
                tabHighlightsAll = cfg.settings.tabHighlightsAll;
            }
            int policy = site.policyIndex(WebsitePolicy::AutoPlay);
            std::string js;
            // BrowserCore's source playback policy only pauses media before user activation.
            if (policy == 2 || (policy == 1 && explicitPolicy)) {
                js += "(function(){try{"
                    "const ct=(document.contentType||'').toLowerCase();"
                    "if(ct.indexOf('video/')===0||ct.indexOf('audio/')===0)return;"
                    "const mode=" + std::to_string(policy) + ";"
                    "let interacted=!!(navigator.userActivation&&navigator.userActivation.hasBeenActive);"
                    "const mark=()=>{interacted=true;};"
                    "['pointerdown','keydown','click'].forEach(e=>window.addEventListener(e,mark,{capture:true,once:true,passive:true}));"
                    "const enforce=(m)=>{if(!m||interacted||(navigator.userActivation&&navigator.userActivation.hasBeenActive))return;"
                    "if(mode===2){if(!m.paused)try{m.pause();}catch(_){}}"
                    "else if(mode===1){if(!m.muted&&!m.paused)try{m.pause();}catch(_){}}};"
                    "document.querySelectorAll('video,audio').forEach(enforce);"
                    "window.addEventListener('play',e=>enforce(e.target),true);"
                    "}catch(_){}})();";
            }
            if (tabHighlightsAll) {
                js += "(function(){try{document.querySelectorAll('a[href],button,input,select,textarea,summary,[role=\"button\"],[role=\"link\"]').forEach(el=>{if(!el.hasAttribute('tabindex'))el.setAttribute('tabindex','0');});}catch(_){}})();";
            }
            // Scriptless documents (standalone MP4/WebM MediaDocuments, ImageDocuments, static HTML)
            // defer V8 context creation until JS runs; force context init so OnContextCreated installs
            // native Safari form controls, Liquid Glass <video> HUD, and fullscreen hooks.
            frame->ExecuteJavaScript(js.empty() ? std::string("void 0;") : js, frame->GetURL(), 0);
        } else if (url.starts_with("file://") || url.starts_with("blob:") || url.starts_with("data:")) {
            frame->ExecuteJavaScript("void 0;", frame->GetURL(), 0);
        }
        releaseDeferredBlankFrameIfNeeded();
#ifdef __APPLE__
        if (nativeContainer_) {
            bool isActive = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                isActive = tabActive_;
            }
            if (isActive) syncMacNativeTabWebFocus(nativeContainer_);
        }
#endif
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onLoadEnd) {
            callbacks_.onLoadEnd(httpStatusCode);
        }
        // Background tabs start WasHidden(true) so media never autoplays before visit.
        // Once the main document finishes loading, capture one real painted frame off-screen
        // so Tab Overview and Hover Previews never stall on a blank favicon placeholder.
        if (!url.empty() && url != "about:blank") {
            bool shouldCaptureBg = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (!tabActive_ && (pendingBackgroundSnapshot_ || !hasCapturedBackgroundFrame_)) {
                    shouldCaptureBg = true;
                }
            }
            if (shouldCaptureBg) requestBackgroundSnapshot();
#if defined(__APPLE__)
            else if (nativeContainer_) scheduleNativePageSnapshot();
#endif
        }
    }

    void OnLoadError(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, ErrorCode errorCode,
                     const CefString& errorText, const CefString& failedUrl) override {
        if (!isPrimaryMainFrame(browser, frame) || detached_.load(std::memory_order_acquire)) return;
        // Chromium can reject a custom scheme before OnBeforeBrowse. Keep
        // the source frame and finish loading as for a cancelled navigation.
        const bool appLink = errorCode == ERR_UNKNOWN_URL_SCHEME && handleAppLink(failedUrl.ToString());
        if (appLink) mainLoadFailed_ = true;
        if (errorCode == ERR_ABORTED || appLink) {
            bool emitStopped = false;
            bool back = false, fwd = false;
            const std::string failed = failedUrl.ToString();
            const bool browserLoading = browser && browser->IsLoading();
            {
                std::lock_guard<std::mutex> lk(mu_);
                const bool matchesPending = pendingMainFrameNavigation_ &&
                    ((!pendingMainFrameUrl_.empty() && pendingMainFrameUrl_ == failed) ||
                     (pendingMainFrameUrl_.empty() && !browserLoading));
                if (matchesPending) {
                    pendingMainFrameNavigation_ = false;
                    pendingMainFrameUrl_.clear();
                    pendingMainFrameBrowserInitiated_ = false;
                    if (!mainFrameLoading_ && !browserLoading && reportedMainLoading_) {
                        reportedMainLoading_ = false;
                        emitStopped = true;
                        back = browser ? browser->CanGoBack() : lastCanGoBack_;
                        fwd = browser ? browser->CanGoForward() : lastCanGoForward_;
                    }
                }
            }
            if (emitStopped && callbacks_.onLoadingStateChange) {
                callbacks_.onLoadingStateChange(false, back, fwd);
            }
            return;
        }
        if (tryFallbackPendingHttpsUpgrade(browser, failedUrl.ToString())) return;
        mainLoadFailed_ = true;
        {
            std::lock_guard<std::mutex> lk(mu_);
            pendingMainFrameNavigation_ = false;
            pendingMainFrameUrl_.clear();
            pendingMainFrameBrowserInitiated_ = false;
            mainFrameLoading_ = false;
            reportedMainLoading_ = false;
            frameDirty_ = false;
            std::vector<uint8_t>().swap(pendingPixels_);
            displayedFrame_ = {};
            pendingSurface_.reset();
            navigationPendingCommit_ = false;
            holdDepartingFrame_ = false;
            std::vector<uint8_t>().swap(deferredBlankPixels_);
            deferredBlankSurface_.reset();
            deferredBlankW_ = 0;
            deferredBlankH_ = 0;
            deferredBlankStdDev_ = 0.0f;
        }
#if defined(__APPLE__)
        surfacePool_.clear();
#endif
        if (callbacks_.onLoadError)
            callbacks_.onLoadError({failedUrl.ToString(), static_cast<int>(errorCode), errorText.ToString()});
    }

    void OnLoadingStateChange(CefRefPtr<CefBrowser> browser,
                              bool isLoading,
                              bool canGoBack,
                              bool canGoForward) override {
        (void)browser;
        if (!isLoading) {
            releaseDeferredBlankFrameIfNeeded();
#ifdef __APPLE__
            if (nativeContainer_) {
                bool isActive = false;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    isActive = tabActive_;
                }
                if (isActive) syncMacNativeTabWebFocus(nativeContainer_);
            }
#endif
        }
        bool effectiveLoading = false;
        bool shouldEmit = true;
        {
            std::lock_guard<std::mutex> lk(mu_);
            const bool navChanged = (canGoBack != lastCanGoBack_ || canGoForward != lastCanGoForward_);
            cefIsLoading_ = isLoading;
            lastCanGoBack_ = canGoBack;
            lastCanGoForward_ = canGoForward;
            if (!isLoading) {
                pendingMainFrameNavigation_ = false;
                pendingMainFrameUrl_.clear();
                pendingMainFrameBrowserInitiated_ = false;
                mainFrameLoading_ = false;
                reportedMainLoading_ = false;
                effectiveLoading = false;
            } else if (mainFrameLoading_ || pendingMainFrameNavigation_ || reportedMainLoading_) {
                reportedMainLoading_ = true;
                effectiveLoading = true;
            } else {
                effectiveLoading = false;
                shouldEmit = navChanged;
            }
        }
        if (shouldEmit && !detached_.load(std::memory_order_acquire) && callbacks_.onLoadingStateChange) {
            callbacks_.onLoadingStateChange(effectiveLoading, canGoBack, canGoForward);
        }
    }

    bool OnCertificateError(CefRefPtr<CefBrowser> browser,
                            cef_errorcode_t cert_error,
                            const CefString& request_url,
                            CefRefPtr<CefSSLInfo> ssl_info,
                            CefRefPtr<CefCallback> callback) override {
        (void)cert_error; (void)ssl_info; (void)callback;
        if (tryFallbackPendingHttpsUpgrade(browser, request_url.ToString())) return true;
        return false;
    }

    // CefRequestHandler: all renderer lifecycle callbacks run on the browser UI thread.
    bool OnRenderProcessUnresponsive(CefRefPtr<CefBrowser> browser,
                                     CefRefPtr<CefUnresponsiveProcessCallback> callback) override {
        if (detached_.load(std::memory_order_acquire) || !callback || !callbacks_.onRenderProcessResponsivenessChanged)
            return false;
        unresponsiveCallback_ = callback;
        callbacks_.onRenderProcessResponsivenessChanged(false);
        return true;
    }

    void OnRenderProcessResponsive(CefRefPtr<CefBrowser> browser) override {
        unresponsiveCallback_ = nullptr;
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onRenderProcessResponsivenessChanged)
            callbacks_.onRenderProcessResponsivenessChanged(true);
    }

    void OnRenderProcessTerminated(CefRefPtr<CefBrowser> browser, TerminationStatus status,
                                   int errorCode, const CefString& errorString) override {
        unresponsiveCallback_ = nullptr;
        LOG(ERROR) << "Safarium renderer terminated: status=" << static_cast<int>(status)
                   << ", error=" << errorCode;
        WebRenderTermination reason = WebRenderTermination::Abnormal;
        switch (status) {
        case TS_PROCESS_CRASHED: reason = WebRenderTermination::Crashed; break;
        case TS_PROCESS_WAS_KILLED: reason = WebRenderTermination::Killed; break;
        case TS_PROCESS_OOM: reason = WebRenderTermination::OutOfMemory; break;
        case TS_LAUNCH_FAILED: reason = WebRenderTermination::LaunchFailed; break;
#if CEF_API_ADDED(15800)
        case TS_EVICTED_FOR_MEMORY: reason = WebRenderTermination::EvictedForMemory; break;
#endif
        default: break;
        }
        if (userTerminatedRenderer_) reason = WebRenderTermination::EvictedForMemory;
        userTerminatedRenderer_ = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            pendingMainFrameNavigation_ = false;
            pendingMainFrameUrl_.clear();
            pendingMainFrameBrowserInitiated_ = false;
            mainFrameLoading_ = false;
            cefIsLoading_ = false;
            reportedMainLoading_ = false;
            std::vector<uint8_t>().swap(pendingPixels_);
            displayedFrame_ = {};
            pendingSurface_.reset();
            frameDirty_ = false;
            hasHeadingBandSample_ = false;
            navigationPendingCommit_ = false;
            holdDepartingFrame_ = false;
            std::vector<uint8_t>().swap(deferredBlankPixels_);
            deferredBlankSurface_.reset();
            deferredBlankW_ = 0;
            deferredBlankH_ = 0;
            deferredBlankStdDev_ = 0.0f;
        }
#if defined(__APPLE__)
        surfacePool_.clear();
#endif
        if (!detached_.load(std::memory_order_acquire) && callbacks_.onRenderProcessTerminated)
            callbacks_.onRenderProcessTerminated(reason);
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
    // StartDownload skips CanDownload, while a main-frame attachment goes
    // straight from CanDownload to OnBeforeDownload. Keep a one-shot decision
    // across those callbacks, never a standing permission for a URL.
    struct DownloadIntent {
        std::string url;
        bool awaitingRequest;
        bool allow;
        std::chrono::steady_clock::time_point expires;
        WebDownloadOptions options;
        std::shared_ptr<SafariumResourceRequestHandler::DownloadRequest> request;
    };

    void rememberDownloadIntent(const std::string& url, bool awaitingRequest, bool allow,
                                WebDownloadOptions options = {}) {
        std::lock_guard lock(mu_);
        if (downloadIntents_.size() >= 32) downloadIntents_.pop_front();
        downloadIntents_.push_back({url, awaitingRequest, allow,
                                    std::chrono::steady_clock::now() + std::chrono::seconds(30), options});
    }

    std::optional<DownloadIntent> takeDownloadIntent(const std::string& url, const std::string& originalUrl) {
        std::lock_guard lock(mu_);
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(downloadIntents_, [&](const auto& intent) {
            return now >= intent.expires || (intent.request && intent.request->failed);
        });
        // Explicit commands belong to the URL before redirection. A direct
        // download of the redirect target may be running at the same time.
        auto it = std::find_if(downloadIntents_.begin(), downloadIntents_.end(), [&](const auto& intent) {
            return !intent.awaitingRequest && intent.url == (originalUrl.empty() ? url : originalUrl);
        });
        if (it == downloadIntents_.end() && originalUrl != url)
            it = std::find_if(downloadIntents_.begin(), downloadIntents_.end(), [&](const auto& intent) {
                return !intent.awaitingRequest && !intent.request && intent.url == url;
            });
        if (it == downloadIntents_.end()) return std::nullopt;
        auto intent = std::move(*it);
        downloadIntents_.erase(it);
        return intent;
    }

    static bool downloadDenied(const std::string& url) {
        return permissionSettings(BrowserSettingsStore::normalizeHost(url)).downloads == "Deny";
    }

    void checkDownloadPermission(CefRefPtr<CefBrowser> browser, const std::string& url,
                                 std::function<void(bool)> respond) {
        if (detached_.load() || callbacks_.backgroundCheck || !browser || !browser->IsValid()) {
            respond(false);
            return;
        }
        // A new target may still have an empty or about:blank main frame.
        auto frame = browser->GetMainFrame();
        const auto page = frame ? frame->GetURL().ToString() : std::string{};
        const auto host = BrowserSettingsStore::normalizeHost(
            page.starts_with("https://") || page.starts_with("http://") ? page : url);
        const auto policy = permissionSettings(host).downloads;
        if (policy == "Ask" && !host.empty() && callbacks_.onDownloadPermissionRequest)
            callbacks_.onDownloadPermissionRequest(host, std::move(respond));
        else
            respond(policy == "Allow" || (policy == "Ask" && host.empty()));
    }

    void startDownload(const std::string& url, WebDownloadOptions options) {
        auto target = browser();
        if (detached_.load() || callbacks_.backgroundCheck || !target || !target->IsValid() ||
            downloadDenied(url)) return;
        rememberDownloadIntent(url, true, true, options);
        target->GetHost()->StartDownload(url);
    }

    bool CanDownload(CefRefPtr<CefBrowser> browser, const CefString& url,
                     const CefString& method) override {
        if (detached_.load() || callbacks_.backgroundCheck) return false;
        const auto target = url.ToString();
        // Only a plain HTTP GET can be retried. Keep POST bodies, blob URLs
        // and renderer-owned streams on their original OnBeforeDownload path.
        if (method != "GET" || !(target.starts_with("https://") || target.starts_with("http://")))
            return true;
        bool pendingNav = false;
        bool browserInitiated = false;
        {
            std::lock_guard lock(mu_);
            // A download link has no pending navigation. Its original
            // request carries the suggested filename and referrer. Let
            // OnBeforeResourceLoad defer it instead of recreating it.
            pendingNav = pendingMainFrameNavigation_ &&
                (pendingMainFrameUrl_.empty() || pendingMainFrameUrl_ == target);
            browserInitiated = pendingNav && pendingMainFrameBrowserInitiated_;
        }
        if (!pendingNav) return true;
        if (browserInitiated) {
            cancelPendingMainFrameNavigation(false);
            if (downloadDenied(target)) return false;
            rememberDownloadIntent(target, false, true);
            return true;
        }
        // CanDownload is synchronous. While consent is outstanding reject
        // this response before Chromium starts writing a temporary file.
        // A remembered decision keeps the original response without a retry.
        struct Decision { bool deferred = false, allowed = false; };
        auto decision = std::make_shared<Decision>();
        checkDownloadPermission(browser, target,
            [decision, browser, target](bool allow) {
                decision->allowed = allow;
                if (decision->deferred && allow && browser->IsValid())
                    browser->GetHost()->StartDownload(target);
            });
        decision->deferred = true;
        if (!decision->allowed) cancelPendingMainFrameNavigation(false);
        return decision->allowed;
    }

    bool OnBeforeDownload(CefRefPtr<CefBrowser> browser,
                          CefRefPtr<CefDownloadItem> download_item,
                          const CefString& suggested_name,
                          CefRefPtr<CefBeforeDownloadCallback> callback) override {
        if (detached_.load() || callbacks_.backgroundCheck || !download_item || !callback) return true;
        const auto itemUrl = download_item->GetURL().ToString();
        const auto decision = takeDownloadIntent(itemUrl, download_item->GetOriginalUrl().ToString());
        cancelPendingMainFrameNavigation(false);
        // A canceled redirect can still reach this callback after the
        // network request has failed and its one-shot intent was discarded.
        if (!download_item->IsInProgress() || (decision && !decision->allow) || downloadDenied(itemUrl))
            return true;
        std::string dir;
        {
            auto& cfg = engineConfig();
            std::lock_guard<std::mutex> lk(cfg.mu);
            dir = cfg.downloadsDir;
        }
        const bool askByDefault = dir == "Ask for each download" || dir == "Ask";
        auto options = decision ? decision->options : WebDownloadOptions{};
        options.saveAs = options.saveAs || askByDefault;
        if (askByDefault || dir.empty()) {
#if defined(_WIN32)
            const char* home = std::getenv("USERPROFILE");
#else
            const char* home = std::getenv("HOME");
#endif
            dir = std::string(home ? home : ".") + "/Downloads";
        }
        std::string name = suggested_name.ToString();
        if (name.empty()) name = "download";
        const auto id = download_item->GetId();
        auto authorizeAndContinue =
            [self = CefRefPtr<SafariumCefClient>(this), callback, dir, name, options, id](bool allow) {
                if (!allow || self->detached_.load()) return;
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                self->authorizedDownloads_[id] = options;
                // CEF routes Save As through OnFileDialog and keeps the
                // accepted filename on this item, never in global settings.
                callback->Continue(dir + "/" + name, options.saveAs);
            };
        if (decision) {
            authorizeAndContinue(true);
            return true;
        }
        checkDownloadPermission(browser, itemUrl, std::move(authorizeAndContinue));
        return true;
    }

    void OnDownloadUpdated(CefRefPtr<CefBrowser> browser,
                           CefRefPtr<CefDownloadItem> download_item,
                           CefRefPtr<CefDownloadItemCallback> callback) override {
        if (detached_.load(std::memory_order_acquire) || !download_item || !callbacks_.onDownloadUpdated ||
            callbacks_.backgroundCheck) return;
        // CEF can report bytes before OnBeforeDownload. Those updates must
        // not create a row, start a flight or dispose of the requesting tab.
        const auto id = download_item->GetId();
        const auto authorized = authorizedDownloads_.find(id);
        if (authorized == authorizedDownloads_.end()) return;
        WebDownloadUpdate u;
        u.id = id;
        u.retryOf = authorized->second.retryOf;
        u.fullPath = download_item->GetFullPath().ToString();
        const bool waitingForPath = authorized->second.saveAs && u.fullPath.empty() && !download_item->IsComplete();
        if (download_item->IsComplete() || download_item->IsCanceled() || download_item->IsInterrupted())
            authorizedDownloads_.erase(authorized);
        else if (!waitingForPath)
            authorized->second.saveAs = false;
        if (waitingForPath) return;
        u.filename = std::filesystem::path(u.fullPath).filename().string();
        if (u.filename.empty()) u.filename = download_item->GetSuggestedFileName().ToString();
        u.url = download_item->GetURL().ToString();
        u.receivedBytes = download_item->GetReceivedBytes();
        u.totalBytes = download_item->GetTotalBytes();
        u.percentComplete = download_item->GetPercentComplete();
        u.inProgress = download_item->IsInProgress();
        u.complete = download_item->IsComplete();
        u.canceled = download_item->IsCanceled() || download_item->IsInterrupted();
        if (download_item->IsInterrupted()) {
            switch (download_item->GetInterruptReason()) {
            case CEF_DOWNLOAD_INTERRUPT_REASON_FILE_NO_SPACE: u.interruption = "disk full"; break;
            case CEF_DOWNLOAD_INTERRUPT_REASON_FILE_ACCESS_DENIED: u.interruption = "access denied"; break;
            case CEF_DOWNLOAD_INTERRUPT_REASON_NETWORK_TIMEOUT: u.interruption = "connection timed out"; break;
            case CEF_DOWNLOAD_INTERRUPT_REASON_NETWORK_DISCONNECTED:
            case CEF_DOWNLOAD_INTERRUPT_REASON_NETWORK_FAILED: u.interruption = "connection lost"; break;
            case CEF_DOWNLOAD_INTERRUPT_REASON_SERVER_CONTENT_LENGTH_MISMATCH: u.interruption = "incomplete file"; break;
            case CEF_DOWNLOAD_INTERRUPT_REASON_SERVER_FORBIDDEN: u.interruption = "server refused download"; break;
            case CEF_DOWNLOAD_INTERRUPT_REASON_USER_CANCELED: break;
            default: u.interruption = "interrupted (" + std::to_string(download_item->GetInterruptReason()) + ")"; break;
            }
        }
        u.paused = download_item->IsPaused();
        if (callback && (u.inProgress || u.paused)) {
            u.setPaused = [callback](bool paused) {
                if (paused) callback->Pause();
                else callback->Resume();
            };
            u.cancel = [callback]() {
                callback->Cancel();
            };
        }
        callbacks_.onDownloadUpdated(u);
    }

    // The hidden extension administrator has its own client. User-facing
    // tabs must never present browser management pages, even on redirects.
    bool OnBeforeBrowse(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request,
                        bool, bool is_redirect) override {
        if (!frame || !frame->IsMain() || !request) return false;
        const auto url = request->GetURL().ToString();
        if (url.starts_with("chrome:") || url.starts_with("chrome-untrusted:")) return true;
        if (const auto& popup = callbacks_.extensionPopup) {
            if (!url.starts_with("chrome-extension://" + popup->id + "/")) {
                if (callbacks_.onOpenNewTab && (url.starts_with("https://") || url.starts_with("http://")))
                    callbacks_.onOpenNewTab(url, OpenDisposition::Default);
                return true;
            }
        }
        if (!callbacks_.privateExtensionHostId.empty()) {
            const std::string allowedPrefix = "chrome-extension://" + callbacks_.privateExtensionHostId + "/";
            if (!url.starts_with(allowedPrefix)) {
                if (callbacks_.onEscapeExtensionHost &&
                    (url.starts_with("https://") || url.starts_with("http://") || url.starts_with("chrome-extension://")))
                    callbacks_.onEscapeExtensionHost(url);
                return true;
            }
        }
        if (isSpeculativePrefetchOrPrerender(request)) return false;
        // OAuth redirects and location changes often have no gesture. The
        // active window still requires explicit confirmation before launch.
        if (isPrimaryMainFrame(browser, frame) && handleAppLink(url)) return true;
        if (!isNonLoadingMainFrameBrowse(frame->GetURL().ToString(), url, request)) {
            if (!detached_.load() && callbacks_.onBeforeMainNavigation) {
                const bool submitting = (request->GetTransitionType() & TT_SOURCE_MASK) == TT_FORM_SUBMIT;
                callbacks_.onBeforeMainNavigation(submitting || isEditableFocused()
                    ? std::chrono::steady_clock::now() : lastEditableBlur_);
            }
            bool promoteLoading = false;
            bool back = false, fwd = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                pendingMainFrameNavigation_ = true;
                pendingMainFrameUrl_ = url;
                if (!is_redirect) {
                    pendingMainFrameBrowserInitiated_ = sameNavigation(browserNavigationUrl_, url);
                    browserNavigationUrl_.clear();
                }
                if (cefIsLoading_ && !reportedMainLoading_) {
                    reportedMainLoading_ = true;
                    promoteLoading = true;
                    if (browser) {
                        lastCanGoBack_ = browser->CanGoBack();
                        lastCanGoForward_ = browser->CanGoForward();
                    }
                    back = lastCanGoBack_;
                    fwd = lastCanGoForward_;
                }
            }
            if (promoteLoading && !detached_.load(std::memory_order_acquire) && callbacks_.onLoadingStateChange) {
                callbacks_.onLoadingStateChange(true, back, fwd);
            }
        }
        return false;
    }

    // CefRequestHandler
    bool OnOpenURLFromTab(CefRefPtr<CefBrowser> browser,
                          CefRefPtr<CefFrame> frame,
                          const CefString& target_url,
                          CefRequestHandler::WindowOpenDisposition target_disposition,
                          bool user_gesture) override {
        (void)browser;
        (void)frame;
        if (user_gesture && handleAppLink(target_url.ToString())) return true;
        OpenDisposition where = OpenDisposition::Default;
        switch (target_disposition) {
        case CEF_WOD_NEW_BACKGROUND_TAB:
            where = OpenDisposition::Background;
            break;
        case CEF_WOD_NEW_FOREGROUND_TAB:
            where = OpenDisposition::Foreground;
            break;
        case CEF_WOD_NEW_WINDOW:
        case CEF_WOD_NEW_POPUP:
            where = OpenDisposition::Window;
            break;
        case CEF_WOD_OFF_THE_RECORD:
            where = OpenDisposition::PrivateWindow;
            break;
        default:
            return false;
        }
        std::string u = target_url.ToString();
        if (!u.empty() && isSafeNavigableUrl(u) &&
            !detached_.load(std::memory_order_acquire) && callbacks_.onOpenNewTab) {
            callbacks_.onOpenNewTab(u, where);
        }
        return true;
    }

    CefRefPtr<CefResourceRequestHandler> GetResourceRequestHandler(
        CefRefPtr<CefBrowser> browser,
        CefRefPtr<CefFrame> frame,
        CefRefPtr<CefRequest> request,
        bool is_navigation,
        bool is_download,
        const CefString& request_initiator,
        bool& disable_default_handling) override {
        (void)frame; (void)is_navigation;
        (void)disable_default_handling;
        std::lock_guard<std::mutex> lk(mu_);
        if (request && request->GetResourceType() == RT_MAIN_FRAME)
            snapshot_ = std::make_shared<RequestPrivacy>();
        CefRefPtr<SafariumResourceRequestHandler> handler =
            new SafariumResourceRequestHandler(currentHost_, private_, snapshot_, pendingHttpsUpgrade_);
        // Bind the referrer to this browser's first request only. A redirect,
        // retry or a different tab opening the same URL must not inherit it.
        if (request && request->GetResourceType() == RT_MAIN_FRAME && !initialLinkTarget_.empty()) {
            if (sameNavigation(initialLinkTarget_, request->GetURL().ToString()))
                handler->initialLinkReferrer = std::move(callbacks_.initialLinkReferrer);
            initialLinkTarget_.clear();
            callbacks_.initialLinkReferrer.clear();
        }
        if (is_download && request) {
            const auto url = request->GetURL().ToString();
            const auto requestId = request->GetIdentifier();
            const auto initiator = request_initiator.ToString();
            const auto now = std::chrono::steady_clock::now();
            for (const auto& intent : downloadIntents_) {
                const auto& chain = intent.request;
                if (!chain || chain->failed || intent.expires <= now || chain->id != requestId) continue;
                if (!requestId && (chain->redirectURL.empty() || chain->redirectURL != url ||
                                   chain->initiator != initiator)) continue;
                chain->redirectURL.clear();
                handler->downloadRequest = chain;
                break;
            }
            for (auto& intent : downloadIntents_) {
                if (handler->downloadRequest) break;
                if (!intent.awaitingRequest || intent.expires <= now ||
                    !sameNavigation(intent.url, url)) continue;
                intent.url = url;
                intent.request = std::make_shared<SafariumResourceRequestHandler::DownloadRequest>();
                intent.request->id = requestId;
                intent.request->initiator = initiator;
                intent.awaitingRequest = false;
                handler->downloadRequest = intent.request;
                break;
            }
            handler->downloadPermission = new DownloadPermissionTask();
            handler->downloadPermission->check =
                [self = CefRefPtr<SafariumCefClient>(this), browser, url, explicitDownload = bool(handler->downloadRequest)]
                (CefRefPtr<CefCallback> continuation) {
                    if (explicitDownload) {
                        if (!self->detached_.load() && !downloadDenied(url)) continuation->Continue();
                        else continuation->Cancel();
                        return;
                    }
                    self->checkDownloadPermission(browser, url, [self, url, continuation](bool allowed) {
                        if (allowed) continuation->Continue();
                        else {
                            // Chromium can still issue OnBeforeDownload for
                            // a canceled resource. Never ask a second time.
                            self->rememberDownloadIntent(url, false, false);
                            continuation->Cancel();
                        }
                    });
                };
        }
        return handler;
    }

    PagePrivacy pagePrivacy() const {
        std::lock_guard lock(mu_);
        std::lock_guard snapshotLock(snapshot_->mutex);
        return snapshot_->page;
    }

private:
    friend class CefWebTab;

    bool tryFallbackPendingHttpsUpgrade(CefRefPtr<CefBrowser> browser, const std::string& failedUrl) {
        if (!pendingHttpsUpgrade_ || !failedUrl.starts_with("https://")) return false;
        std::string fallbackHttp;
        std::string fallbackHost;
        {
            std::lock_guard lock(pendingHttpsUpgrade_->mutex);
            if (!pendingHttpsUpgrade_->active) return false;
            const std::string failedHost = sx::privacy::NormalizeHost(sx::privacy::ExtractHostFromURL(failedUrl));
            if (failedHost != pendingHttpsUpgrade_->host && failedUrl != pendingHttpsUpgrade_->upgradedHttpsUrl)
                return false;
            fallbackHttp = pendingHttpsUpgrade_->originalHttpUrl;
            fallbackHost = pendingHttpsUpgrade_->host;
            pendingHttpsUpgrade_->active = false;
        }
        if (fallbackHttp.empty() || fallbackHost.empty()) return false;
        sx::privacy::SXPrivacyEngine::Shared().AddSessionHTTPSFallbackHost(fallbackHost, private_);
        if (browser) {
            if (CefCurrentlyOn(TID_UI)) {
                if (auto f = browser->GetMainFrame(); f && f->IsValid()) f->LoadURL(fallbackHttp);
            } else {
                class FallbackLoadTask final : public CefTask {
                    CefRefPtr<CefBrowser> b_;
                    std::string url_;
                public:
                    FallbackLoadTask(CefRefPtr<CefBrowser> b, std::string u) : b_(std::move(b)), url_(std::move(u)) {}
                    void Execute() override {
                        if (b_ && b_->IsValid()) {
                            if (auto f = b_->GetMainFrame(); f && f->IsValid()) f->LoadURL(url_);
                        }
                    }
                    IMPLEMENT_REFCOUNTING(FallbackLoadTask);
                };
                CefPostTask(TID_UI, new FallbackLoadTask(browser, fallbackHttp));
            }
        }
        return true;
    }

    std::shared_ptr<PendingHttpsUpgradeState> pendingHttpsUpgrade_ = std::make_shared<PendingHttpsUpgradeState>();
    std::unordered_map<uint32_t, WebDownloadOptions> authorizedDownloads_;
    struct PendingPermission {
        std::optional<uint64_t> prompt;
        std::shared_ptr<std::function<void(bool)>> respond;
    };
    uint64_t nextPermission_ = 0;
    std::map<uint64_t, PendingPermission> permissionRequests_;

    void requestPermission(bool media, std::optional<uint64_t> prompt, const std::string& host,
                           uint32_t mask, std::function<void(bool)> reply) {
        if (detached_.load(std::memory_order_acquire) || !callbacks_.onPermission || callbacks_.backgroundCheck) {
            reply(false);
            return;
        }
        const PermissionKey key{media, private_, host, mask};
        if (!host.empty()) {
            auto remembered = sessionPermissions.find(key);
            if (remembered != sessionPermissions.end()) { reply(remembered->second); return; }
        }
        std::erase_if(permissionRequests_, [](const auto& pair) { return !*pair.second.respond; });
        auto shared = std::make_shared<std::function<void(bool)>>(std::move(reply));
        const auto id = ++nextPermission_;
        permissionRequests_.emplace(id, PendingPermission{prompt, shared});
        auto detail = !media && mask == CEF_PERMISSION_TYPE_NOTIFICATIONS ? "Notifications appear in Notification Center." : "";
        callbacks_.onPermission(id, permissionQuestion(mask, host, media), detail, [shared, key, host](bool allow) {
            auto done = std::exchange(*shared, {});
            if (!done) return;
            if (!host.empty()) sessionPermissions[key] = allow;
            done(allow);
        });
    }

    void cancelPermissionRequests() {
        auto current = std::exchange(permissionRequests_, {});
        for (auto& [id, request] : current) {
            if (callbacks_.onPermissionDismiss) callbacks_.onPermissionDismiss(id);
            if (auto done = std::exchange(*request.respond, {})) done(false);
        }
    }
    bool shouldDeferBackgroundMedia() const {
        std::lock_guard<std::mutex> lk(mu_);
        return !tabActive_ && !hasEverBeenActivated_;
    }

    bool hasEverBeenActivated() const {
        std::lock_guard<std::mutex> lk(mu_);
        return hasEverBeenActivated_;
    }

    void pushBackgroundMediaGate(CefRefPtr<CefBrowser> b) {
        if (!b) return;
        const bool deferMedia = shouldDeferBackgroundMedia();
        std::vector<CefString> frameIds;
        b->GetFrameIdentifiers(frameIds);
        if (frameIds.empty()) {
            if (auto main = b->GetMainFrame(); main && main->IsValid()) {
                auto msg = CefProcessMessage::Create("sx.bg_media_gate");
                msg->GetArgumentList()->SetBool(0, deferMedia);
                main->SendProcessMessage(PID_RENDERER, msg);
            }
            return;
        }
        for (const auto& fid : frameIds) {
            if (auto f = b->GetFrameByIdentifier(fid); f && f->IsValid()) {
                auto msg = CefProcessMessage::Create("sx.bg_media_gate");
                msg->GetArgumentList()->SetBool(0, deferMedia);
                f->SendProcessMessage(PID_RENDERER, msg);
            }
        }
    }

    void setTabActive(bool active) {
        if (active) nextDisplayCheck_ = {};
        CefRefPtr<CefBrowser> b;
        bool shouldUnmuteAuto = false;
        bool shouldAutoMute = false;
        bool shouldHide = false;
        bool shouldUnhide = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (tabActive_ == active && (active || hasEverBeenActivated_ || autoMutedForBackgroundLoad_)) {
                return;
            }
            b = browser_;
            if (active) {
                tabActive_ = true;
#if defined(__APPLE__)
                nativeTempUnhidden_ = false;
                // A decoded thumbnail may still be waiting for consumeFrame.
                if (nativeContainer_ && !pendingSurface_ && !pendingPixels_.empty()) {
                    std::vector<uint8_t>().swap(pendingPixels_);
                    frameDirty_ = false;
                }
#endif
                hasEverBeenActivated_ = true;
                tempUnhiddenForSnapshot_ = false;
                pendingBackgroundSnapshot_ = false;
                tempSnapshotPaints_ = 0;
                if (autoMutedForBackgroundLoad_) {
                    autoMutedForBackgroundLoad_ = false;
                    shouldUnmuteAuto = !userMuted_;
                }
                shouldUnhide = !(hostWindowOccluded_ && !pipActive_
#if defined(__APPLE__)
                    && !nativeFullscreen_
#endif
                );
                shouldHide = !shouldUnhide && !frameObserver_ && !pipActive_;
            } else {
                tabActive_ = false;
                shouldHide = !frameObserver_ && !pipActive_;
                if (!hasEverBeenActivated_ && !userMuted_) {
                    autoMutedForBackgroundLoad_ = true;
                    shouldAutoMute = true;
                }
            }
        }
        if (b && b->GetHost()) {
#if defined(__APPLE__)
            if (active) {
                lastPaintBurstAt_ = std::chrono::steady_clock::now();
                steadyPaintCooldownMs_ = 1500;
                layerTreeBurstPaused_ = false;
                layerTreeBurstCount_ = 0;
                layerTreeBurstWindowStart_ = {};
            }
            watchNativePaints(b, active);
#endif
            if (shouldUnmuteAuto) b->GetHost()->SetAudioMuted(false);
            if (shouldUnhide) {
                b->GetHost()->WasHidden(false);
                b->GetHost()->Invalidate(PET_VIEW);
            }
            if (shouldHide) {
                b->GetHost()->WasHidden(true);
#if defined(__APPLE__)
                if (nativeContainer_) notifyMacNativeTabHidden(nativeContainer_);
#endif
                if (shouldAutoMute && !b->GetHost()->IsAudioMuted()) {
                    b->GetHost()->SetAudioMuted(true);
                }
            }
            pushBackgroundMediaGate(b);
        }
        if (!active) {
            // A hidden tab is still a live document. Release our cached pixels
            // only. Purging V8 here leaves the compositor scrolling a dead page.
            {
                std::lock_guard<std::mutex> lk(mu_);
                deferredBlankSurface_.reset();
                std::vector<uint8_t>().swap(deferredBlankPixels_);
                deferredBlankW_ = 0;
                deferredBlankH_ = 0;
                deferredBlankStdDev_ = 0.0f;
            }
#if defined(__APPLE__)
            surfacePool_.trimIdle();
#endif
        }
    }

    void releaseCachedFrame() {
#if defined(__APPLE__)
        frameReleaseGen_.fetch_add(1, std::memory_order_acq_rel);
#endif
        {
            std::lock_guard<std::mutex> lk(mu_);
            pendingSurface_.reset();
            deferredBlankSurface_.reset();
            displayedFrame_ = {};
            std::vector<uint8_t>().swap(pendingPixels_);
            std::vector<uint8_t>().swap(deferredBlankPixels_);
            pendingW_ = 0;
            pendingH_ = 0;
            deferredBlankW_ = 0;
            deferredBlankH_ = 0;
            deferredBlankStdDev_ = 0.0f;
            frameDirty_ = false;
        }
#if defined(__APPLE__)
        surfacePool_.clear();
#endif
    }

    void setHostWindowOccluded(bool occluded) {
        CefRefPtr<CefBrowser> b;
        bool shouldHide = false;
        bool shouldUnhide = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (hostWindowOccluded_ == occluded) return;
            hostWindowOccluded_ = occluded;
            b = browser_;
            if (!tabActive_ || frameObserver_ || pipActive_
#if defined(__APPLE__)
                || nativeFullscreen_
#endif
            ) {
                return;
            }
            if (occluded) {
                shouldHide = true;
            } else {
                shouldUnhide = true;
            }
        }
        if (b && b->GetHost()) {
            if (shouldHide) {
                b->GetHost()->WasHidden(true);
            } else if (shouldUnhide) {
                b->GetHost()->WasHidden(false);
                b->GetHost()->Invalidate(PET_VIEW);
            }
        }
    }

    void setAudioMuted(bool muted) {
        CefRefPtr<CefBrowser> b;
        {
            std::lock_guard<std::mutex> lk(mu_);
            userMuted_ = muted;
            autoMutedForBackgroundLoad_ = false;
            b = browser_;
        }
        if (b && b->GetHost()) {
            b->GetHost()->SetAudioMuted(muted);
        }
    }

    bool hasPlayableVideo() const {
        std::lock_guard<std::mutex> lk(mu_);
        return !pipVideoFrames_.empty();
    }

    void setPictureInPictureActive(bool active) {
        CefRefPtr<CefBrowser> b;
        bool shouldUnhide = false;
        bool shouldHide = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (pipActive_ == active) return;
            pipActive_ = active;
            b = browser_;
            if (active) {
                shouldUnhide = !(hostWindowOccluded_ && !pipActive_
#if defined(__APPLE__)
                    && !nativeFullscreen_
#endif
                );
                shouldHide = !shouldUnhide && !frameObserver_ && !pipActive_;
            } else if (!tabActive_ && !frameObserver_) {
                shouldHide = true;
            }
        }
        if (b && b->GetHost()) {
            if (shouldUnhide) b->GetHost()->WasHidden(false);
            else if (shouldHide) b->GetHost()->WasHidden(true);
        }
    }

    CefRefPtr<CefFrame> resolvePipFrame(CefRefPtr<CefBrowser> b) const {
        if (!b) return nullptr;
        std::string targetId;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!activePipFrameId_.empty()) {
                targetId = activePipFrameId_;
            } else if (!pipVideoFrames_.empty()) {
                auto mf = b->GetMainFrame();
                if (mf && pipVideoFrames_.count(mf->GetIdentifier().ToString())) {
                    return mf;
                }
                targetId = *pipVideoFrames_.begin();
            }
        }
        if (!targetId.empty()) {
            if (auto f = b->GetFrameByIdentifier(targetId); f && f->IsValid()) return f;
        }
        return b->GetMainFrame();
    }

    bool isAudioMuted() const {
        CefRefPtr<CefBrowser> b;
        bool autoMuted = false;
        bool uMuted = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            autoMuted = autoMutedForBackgroundLoad_;
            uMuted = userMuted_;
            b = browser_;
        }
        if (autoMuted) return false;
        if (b && b->GetHost()) return b->GetHost()->IsAudioMuted();
        return uMuted;
    }

    void requestBackgroundSnapshot() {
#if defined(__APPLE__)
        if (nativeContainer_) {
            // Native zoom is already composited. Avoid a full JPEG capture
            // on each scale update and refresh once when the gesture ends.
            if (pinchInteractionActive_.load()) return;
            // Defer automatic readbacks during a pinch or a pinned video.
            // Ordinary pans at a settled zoom still need fresh rows. Swipe and
            // overview captures still use requestNativeBackdropSnapshot directly.
            const auto now = std::chrono::steady_clock::now();
            if (now < deferCaptureUntil_) {
                if (deferredCaptureScheduled_) return;
                deferredCaptureScheduled_ = true;
                const auto delay = std::chrono::duration_cast<std::chrono::nanoseconds>(deferCaptureUntil_ - now);
                CefRefPtr<SafariumCefClient> self(this);
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay.count()), dispatch_get_main_queue(), ^{
                    self->deferredCaptureScheduled_ = false;
                    if (self->detached_.load() || !self->nativeContainer_) return;
                    {
                        std::lock_guard<std::mutex> lock(self->mu_);
                        if (!self->tabActive_) return;
                    }
                    self->requestBackgroundSnapshot();
                });
                return;
            }
            // Keep at most one viewport capture in flight through JPEG decode.
            // Collapse any intervening scroll events into one latest-frame read.
            if (backdropCapturePending_) {
                backdropCaptureAgain_ = true;
                return;
            }
            backdropCapturePending_ = true;
            requestNativeBackdropSnapshot([this](auto, int, int) {
                backdropCapturePending_ = false;
                if (!std::exchange(backdropCaptureAgain_, false) || !nativeContainer_ || detached_.load()) return;
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    if (!tabActive_) return;
                }
                requestBackgroundSnapshot();
            });
            return;
        }
#endif
        CefRefPtr<CefBrowser> b;
        bool active = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            b = browser_;
            active = tabActive_ || bool(frameObserver_);
            if (!b) {
                pendingBackgroundSnapshot_ = true;
                return;
            }
            if (!active) {
                pendingBackgroundSnapshot_ = false;
                tempUnhiddenForSnapshot_ = true;
                tempSnapshotPaints_ = 0;
                tempSnapshotStartedAt_ = std::chrono::steady_clock::now();
            }
        }
        if (b && b->GetHost()) {
            if (!active) {
                // Force Chromium's OSR RenderWidgetHostView to allocate a real surface
                // and schedule a compositor BeginMainFrame even if hidden since creation.
                b->GetHost()->WasHidden(false);
                b->GetHost()->WasResized();
                b->GetHost()->NotifyScreenInfoChanged();
            }
            b->GetHost()->Invalidate(PET_VIEW);
        }
    }

    mutable std::mutex mu_;
    CefRefPtr<CefBrowser> browser_;
    int widthPt_ = 1280;
    int heightPt_ = 800;
    float scaleFactor_ = 2.0f;
    uint64_t faviconGeneration_ = 0;
    std::string currentHost_;
    std::shared_ptr<RequestPrivacy> snapshot_ = std::make_shared<RequestPrivacy>();
    std::string pendingUrl_;
    bool darkMode_ = false;
    bool tabActive_ = true;
    bool hostWindowOccluded_ = false;
    std::chrono::steady_clock::time_point nextDisplayCheck_{};
    bool hasEverBeenActivated_ = true;
    bool autoMutedForBackgroundLoad_ = false;
    bool userMuted_ = false;
    bool tempUnhiddenForSnapshot_ = false;
    bool pendingBackgroundSnapshot_ = false;
    bool hasCapturedBackgroundFrame_ = false;
    int tempSnapshotPaints_ = 0;
    std::chrono::steady_clock::time_point tempSnapshotStartedAt_{};
    CefRefPtr<CefJSDialogCallback> pendingJsDialog_;
    CefRefPtr<CefFileDialogCallback> pendingFileDialog_;
    CefRefPtr<CefRunContextMenuCallback> pendingContextMenu_;
    CefRefPtr<CefUnresponsiveProcessCallback> unresponsiveCallback_;
    bool userTerminatedRenderer_ = false;
    bool mainLoadFailed_ = false;
    bool mainFrameLoading_ = false;
    bool pendingMainFrameNavigation_ = true;
    bool pendingMainFrameBrowserInitiated_ = false;
    bool cefIsLoading_ = false;
    bool reportedMainLoading_ = false;
    bool lastCanGoBack_ = false;
    bool lastCanGoForward_ = false;
    std::string initialLinkTarget_;
    std::string pendingMainFrameUrl_;
    std::string browserNavigationUrl_;
    std::deque<DownloadIntent> downloadIntents_;
    std::string lastMainAddress_;
    std::set<std::string> audibleFrames_;
    std::set<std::string> pipVideoFrames_;
    std::string activePipFrameId_;
    bool pipActive_ = false;
    std::atomic<bool> editableFocused_{false};
    std::chrono::steady_clock::time_point lastEditableBlur_{};
    std::atomic<bool> detached_{false};
    std::atomic<uint32_t> currentDragOp_{lg::DragOperation::None};
    bool closed_ = false;
    int windowedTopInset_ = 0;
    bool refractiveGlass_ = false;
    const bool private_;
    WebTabCallbacks callbacks_;
    WebTab::FrameObserver frameObserver_;
    CefRefPtr<CefBrowser> inspectedPage_;
    std::vector<uint8_t> pendingPixels_;
    lg::Image displayedFrame_;
    std::shared_ptr<lg::NativeImageSurface> pendingSurface_;
    int pendingW_ = 0;
    int pendingH_ = 0;
    int pendingDirtyMinY_ = 0;
    int consumedDirtyMinY_ = 0;
    bool frameDirty_ = false;
    bool navigationPendingCommit_ = false;
    bool holdDepartingFrame_ = false;
    std::chrono::steady_clock::time_point paintHoldStartedAt_{};
    std::vector<uint8_t> deferredBlankPixels_;
    std::shared_ptr<lg::NativeImageSurface> deferredBlankSurface_;
    int deferredBlankW_ = 0;
    int deferredBlankH_ = 0;
    float deferredBlankStdDev_ = 0.0f;
#if defined(__APPLE__)
    CefMacSurfacePool surfacePool_;
    uintptr_t nativeContainer_ = 0;
    uint64_t nativePageRevision_ = 0;
    bool nativeReloadBoundary_ = false;
    CefRefPtr<CefRegistration> snapshotObserverReg_;
    int pendingSnapshotCmdId_ = 0;
    uint64_t pendingSnapshotPageRevision_ = 0;
    std::chrono::steady_clock::time_point snapshotDeadline_{};
    bool awaitingPaintBaseline_ = false;
    bool watchNativePaints_ = false;
    bool layerTreeEnabled_ = false;
    std::optional<std::chrono::steady_clock::time_point> opaqueHeaderSince_;
    bool stickyHeaderSnapshotSettled_ = false;
    bool layerTreeBurstPaused_ = false;
    int layerTreeBurstCount_ = 0;
    std::chrono::steady_clock::time_point layerTreeBurstWindowStart_{};
    std::atomic<bool> liveBackdropStreaming_{false};
    std::atomic<uint64_t> frameReleaseGen_{0};
    std::chrono::steady_clock::time_point lastPaintBurstAt_{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point lastPaintSnapshotAt_{};
    std::chrono::steady_clock::time_point lastPaintEventAt_{};
    int steadyPaintCooldownMs_ = 800;
    std::atomic<bool> screencastDecodeInFlight_{false};
    std::function<void(int)> fullscreenCursorObserver_;
    bool nativeFullscreen_ = false;
    bool fullscreenVideoSource_ = false;
    bool paintRefreshPending_ = false;
    std::string documentLayer_;
    int documentPaints_ = 0;
    CefCaptureViewport lastViewport_, pendingSnapshotViewport_;
    std::chrono::steady_clock::time_point deferCaptureUntil_{};
    bool deferredCaptureScheduled_ = false;
    bool backdropCapturePending_ = false;
    bool backdropCaptureAgain_ = false;
    bool snapshotInFlight_ = false;
    bool snapshotQueuedAfterInFlight_ = false;
    bool pendingSnapshotThumbnailOnly_ = false;
    bool nativeTempUnhidden_ = false;
    std::vector<WebTab::LiveFrameCallback> activeSnapshotWaiters_;
    std::vector<WebTab::LiveFrameCallback> queuedSnapshotWaiters_;
    std::atomic<uint64_t> zoomSnapshotGen_{0};
#endif
    bool isNavigationBusy() const {
        std::lock_guard<std::mutex> lk(mu_);
        return navigationPendingCommit_ || holdDepartingFrame_ || mainFrameLoading_ ||
               pendingMainFrameNavigation_;
    }

    std::atomic<bool> pinchInteractionActive_{false};
    float lastFrameStdDev_ = 0.0f;
    float headingBandMeanLum_ = 0.0f;
    float headingBandMaxLum_ = 0.0f;
    float headingBandMinLum_ = 255.0f;
    bool hasHeadingBandSample_ = false;

    IMPLEMENT_REFCOUNTING(SafariumCefClient);
};

// Only tab-owned browser operations can register a reply. Detaching a tab drops
// all pending callbacks, including requests queued for a previous window.
class NativeDevToolsClient final : public ChromeToolClient, public CefLifeSpanHandler,
                                  public CefLoadHandler, public CefDisplayHandler,
                                  public CefRequestHandler {
public:
    NativeDevToolsClient(CefRefPtr<SafariumCefClient> owner, CefRefPtr<CefBrowser> inspected,
                         DevToolsDock dock, bool disableCache)
        : owner_(owner), inspected_(inspected), dock_(dock), disableCache_(disableCache) {
        ++outstandingBrowsers;
    }
    ~NativeDevToolsClient() override { if (!closed_) --outstandingBrowsers; }

    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
    CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
    CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
    CefRefPtr<CefKeyboardHandler> GetKeyboardHandler() override { return this; }
    CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
    bool OnBeforeBrowse(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                        CefRefPtr<CefRequest> request, bool userGesture, bool) override {
        if (!frame || !frame->IsMain() || !request) return false;
        const auto url = request->GetURL().ToString();
        if (url.starts_with("devtools://") || url == "about:blank") return false;
        if (userGesture) owner_->openDevToolsLink(url);
        return true;
    }
    bool OnPreKeyEvent(CefRefPtr<CefBrowser>, const CefKeyEvent& event,
                       CefEventHandle, bool*) override {
#ifdef __APPLE__
        constexpr auto primary = EVENTFLAG_COMMAND_DOWN;
#else
        constexpr auto primary = EVENTFLAG_CONTROL_DOWN;
#endif
        if ((event.type == KEYEVENT_RAWKEYDOWN || event.type == KEYEVENT_KEYDOWN) &&
            event.windows_key_code == 'W' && (event.modifiers & primary) &&
            !(event.modifiers & EVENTFLAG_ALT_DOWN)) {
            owner_->notifyDevToolsAction("close");
            return true;
        }
        return false;
    }
    bool ready() const { return ready_ && !closing_ && !closed_; }
    bool closed() const { return closed_; }
    bool closing() const { return closing_; }
    void activate() {
#ifdef __APPLE__
        if (!closing_ && !closed_) focusNativeDevToolsWindow(window_.window);
#elif defined(_WIN32)
        if (!closing_ && !closed_) focusNativeDevToolsWindow(window_);
#endif
    }
    bool focused() const {
#ifdef __APPLE__
        return !closing_ && !closed_ && nativeDevToolsWindowFocused(window_.window);
#elif defined(_WIN32)
        return !closing_ && !closed_ && nativeDevToolsWindowFocused(window_);
#else
        return false;
#endif
    }
    bool presented() const {
        if (!ready() || !layoutApplied_) return false;
#ifdef __APPLE__
        return nativeDevToolsWindowVisible(window_.window);
#else
        return true;
#endif
    }

    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
        browser_ = browser;
        if (closing_) {
            browser->GetHost()->CloseBrowser(true);
            return;
        }
        setCacheDisabled(true);
        updateWindow();
    }

    void OnLoadEnd(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, int) override {
        if (!frame || !frame->IsMain() || !frame->GetURL().ToString().starts_with("devtools://")) return;
#ifdef _WIN32
        updateWindow();
#endif
        frame->ExecuteJavaScript(kSXDevToolsThemeJS, frame->GetURL(), 0);
        static const std::string fonts =
            installPageFont("SafariumInspector", safarium::embedded_font::Inter_Regular_otf, "400") +
            installPageFont("SafariumCode", safarium::embedded_font::RobotoMono_Variable_ttf, "100 700") +
            "document.documentElement.style.setProperty('--default-font-family','SafariumInspector,sans-serif','important');"
            "document.documentElement.style.setProperty('--monospace-font-family','SafariumCode,monospace','important');"
            "document.documentElement.style.setProperty('--source-code-font-family','SafariumCode,monospace','important');";
        frame->ExecuteJavaScript(fonts, frame->GetURL(), 0);
        ready_ = true;
        pushDockMode();
    }

    bool OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t, const CefString& message,
                          const CefString& source, int) override {
        const std::string text = message.ToString();
        if (!text.starts_with("__sxdt:") || !source.ToString().starts_with("devtools://")) return false;
        const auto action = text.substr(7);
        if (action == "close" || action == "left" || action == "bottom" ||
            action == "right" || action == "separate") {
            owner_->notifyDevToolsAction(action);
            return true;
        }
        return false;
    }

    bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int,
                       const CefString& targetUrl, const CefString&, CefLifeSpanHandler::WindowOpenDisposition,
                       bool, const CefPopupFeatures&, CefWindowInfo&, CefRefPtr<CefClient>&,
                       CefBrowserSettings&, CefRefPtr<CefDictionaryValue>&, bool*) override {
        owner_->openDevToolsLink(targetUrl.ToString());
        return true;
    }

    bool DoClose(CefRefPtr<CefBrowser> browser) override {
#if defined(__APPLE__)
        if (dock_ != DevToolsDock::Separate && browser && browser->GetHost()) {
            void* cefView = static_cast<void*>(browser->GetHost()->GetWindowHandle());
            if (cefView) return detachMacNativeTabContainerFromWindow(0, cefView);
        }
#else
        (void)browser;
#endif
        return false;
    }

    void OnBeforeClose(CefRefPtr<CefBrowser>) override {
        setCacheDisabled(false);
#ifdef _WIN32
        releaseNativeDevToolsWindow(window_);
#endif
        browser_ = nullptr;
        closed_ = true;
        ready_ = false;
        --outstandingBrowsers;
        owner_->notifyDevToolsClosed();
    }

    void layout(DevToolsDock dock, uintptr_t owner, lg::Rect bounds, bool visible) {
#ifdef _WIN32
        setNativeDevToolsDarkMode(window_, owner_->darkAppearance());
#endif
        const bool changedDock = dock_ != dock;
        const bool changed = changedDock || nativeOwner_ != owner || visible_ != visible ||
            bounds_.x != bounds.x || bounds_.y != bounds.y || bounds_.w != bounds.w || bounds_.h != bounds.h;
        dock_ = dock;
        nativeOwner_ = owner;
        bounds_ = bounds;
        visible_ = visible;
        if (changed || !layoutApplied_
#ifdef _WIN32
            // CEF can replace or reposition the child after the host's WM_SIZE.
            || visible_
#elif defined(__APPLE__)
            || (dock_ != DevToolsDock::Separate && visible_)
#endif
        ) updateWindow();
        if (changedDock) pushDockMode();
    }

    void close() {
        if (closing_ || closed_) return;
        closing_ = true;
        if (inspected_ && inspected_->IsValid()) inspected_->GetHost()->CloseDevTools();
        else if (browser_) browser_->GetHost()->CloseBrowser(true);
    }

private:
    void setCacheDisabled(bool disabled) {
        if (!disableCache_ || !inspected_ || !inspected_->IsValid()) return;
        auto params = CefDictionaryValue::Create();
        params->SetBool("cacheDisabled", disabled);
        inspected_->GetHost()->ExecuteDevToolsMethod(0, "Network.setCacheDisabled", params);
    }
    void updateWindow() {
        if (!browser_ || closing_) return;
#ifdef _WIN32
        setNativeDevToolsDarkMode(window_, owner_->darkAppearance());
#endif
        const auto handle = browser_->GetHost()->GetWindowHandle();
#if defined(__linux__)
        const auto native = static_cast<uintptr_t>(handle);
#else
        const auto native = reinterpret_cast<uintptr_t>(handle);
#endif
        layoutApplied_ = layoutNativeDevTools(window_, native, nativeOwner_, bounds_,
                                              dock_ != DevToolsDock::Separate && nativeOwner_, visible_);
    }
    void pushDockMode() {
        if (!ready() || !browser_) return;
        const char* mode = dock_ == DevToolsDock::Left ? "left" :
                           dock_ == DevToolsDock::Right ? "right" :
                           dock_ == DevToolsDock::Separate ? "separate" : "bottom";
        if (auto frame = browser_->GetMainFrame())
            frame->ExecuteJavaScript(std::string("window.__sxDevToolsDock && window.__sxDevToolsDock('") +
                                     mode + "');", frame->GetURL(), 0);
    }

    CefRefPtr<SafariumCefClient> owner_;
    CefRefPtr<CefBrowser> inspected_, browser_;
    DevToolsDock dock_;
    bool disableCache_ = false, ready_ = false, closing_ = false, closed_ = false;
    uintptr_t nativeOwner_ = 0;
    lg::Rect bounds_{};
    bool visible_ = true;
    bool layoutApplied_ = false;
    DevToolsWindowState window_{};
    IMPLEMENT_REFCOUNTING(NativeDevToolsClient);
};

class PageReplies final : public CefDevToolsMessageObserver {
    using Clock = std::chrono::steady_clock;
    struct Pending { Clock::time_point deadline; std::function<void(Json)> done; WebTab::RequestScope scope; };
    std::map<int, Pending> requests_;
    int readerWait_ = 0, liveTextWait_ = 0;
public:
    void add(int id, std::function<void(Json)> done, WebTab::RequestScope scope) {
        const bool wait = scope == WebTab::RequestScope::ReaderAction || scope == WebTab::RequestScope::LiveText;
        if (wait) {
            int& previous = scope == WebTab::RequestScope::ReaderAction ? readerWait_ : liveTextWait_;
            requests_.erase(previous);
            previous = id;
        }
        auto deadline = wait ? Clock::time_point::max() : Clock::now() + std::chrono::seconds(2);
        requests_[id] = {deadline, std::move(done), scope};
    }
    void expire() {
        auto now = Clock::now();
        std::vector<std::function<void(Json)>> timedOut;
        for (auto it = requests_.begin(); it != requests_.end();) {
            if (it->second.deadline > now) { ++it; continue; }
            timedOut.push_back(std::move(it->second.done));
            it = requests_.erase(it);
        }
        for (auto& done : timedOut) done({});
    }
    void clearWindowRequests() {
        requests_.erase(liveTextWait_);
        liveTextWait_ = 0;
        std::erase_if(requests_, [](const auto& entry) {
            return entry.second.scope == WebTab::RequestScope::Window;
        });
    }
    void clear() {
        requests_.clear();
        readerWait_ = 0;
        liveTextWait_ = 0;
    }
    void OnDevToolsMethodResult(CefRefPtr<CefBrowser>, int id, bool ok, const void* bytes, size_t size) override {
        auto req = requests_.extract(id);
        if (req.empty()) return;
        if (id == readerWait_) readerWait_ = 0;
        if (id == liveTextWait_) liveTextWait_ = 0;
        Json value;
        if (ok && bytes && size && !Json::parse(std::string(static_cast<const char*>(bytes), size), value)) value = {};
        req.mapped().done(std::move(value));
    }
    IMPLEMENT_REFCOUNTING(PageReplies);
};

class HistorySnapshotVisitor final : public CefNavigationEntryVisitor {
public:
    Json entries = Json::array();
    int currentIndex = -1;
    bool Visit(CefRefPtr<CefNavigationEntry> entry, bool current, int index, int) override {
        if (!entry || !entry->IsValid()) return true;
        Json item = Json::object();
        item["index"] = Json(index);
        item["url"] = Json(entry->GetURL().ToString());
        item["title"] = Json(entry->GetTitle().ToString());
        item["hasPostData"] = Json(entry->HasPostData());
        if (current) currentIndex = int(entries.aval.size());
        entries.push(std::move(item));
        return true;
    }
    IMPLEMENT_REFCOUNTING(HistorySnapshotVisitor);
};

class CefWebTab final : public WebTab {
public:
    CefWebTab(CefRefPtr<SafariumCefClient> client) : client_(std::move(client)) {}

    ~CefWebTab() override { close(); }
    int browserIdentifier() const override {
        auto browser = client_->browser();
        return browser ? browser->GetIdentifier() : 0;
    }
#if defined(__APPLE__) && defined(SAFARIUM_HEADLESS_TESTS)
    bool layerTreeEnabledForTesting() const { return client_->layerTreeEnabled_; }
#endif

    void setCallbacks(WebTabCallbacks callbacks) override {
        if (replies_) replies_->clearWindowRequests();
        client_->setCallbacks(std::move(callbacks));
    }

    void navigate(const std::string& url, bool browserInitiated = true) override {
        client_->queueOrNavigate(url, browserInitiated);
    }

    void goBack() override {
        if (auto b = client_->browser()) {
            if (b->CanGoBack()) {
                if (b->IsLoading()) b->StopLoad();
                client_->armPendingMainFrameNavigation();
                client_->armNavigationPaintHold();
                b->GoBack();
            }
        }
    }

    void goForward() override {
        if (auto b = client_->browser()) {
            if (b->CanGoForward()) {
                if (b->IsLoading()) b->StopLoad();
                client_->armPendingMainFrameNavigation();
                client_->armNavigationPaintHold();
                b->GoForward();
            }
        }
    }

    bool reload(bool ignoreCache) override {
        if (auto b = client_->browser()) {
            client_->armPendingMainFrameNavigation();
            client_->armNavigationPaintHold();
            if (hasPostData(0)) {
                if (auto host = b->GetHost()) {
                    auto params = CefDictionaryValue::Create();
                    params->SetBool("ignoreCache", ignoreCache);
                    if (host->ExecuteDevToolsMethod(0, "Page.reload", params) > 0) return true;
                }
            }
            if (ignoreCache) b->ReloadIgnoreCache();
            else b->Reload();
            return true;
        }
        return false;
    }

    bool hasPostData(int offset = 0) const override {
        auto b = client_->browser();
        auto host = b ? b->GetHost() : nullptr;
        if (!host) return false;
        if (offset == 0) {
            auto entry = host->GetVisibleNavigationEntry();
            return entry && entry->IsValid() && entry->HasPostData();
        }
        CefRefPtr<HistorySnapshotVisitor> visitor = new HistorySnapshotVisitor();
        host->GetNavigationEntries(visitor, false);
        const int target = visitor->currentIndex + offset;
        if (target < 0 || target >= int(visitor->entries.aval.size())) return false;
        return visitor->entries.aval[target].get("hasPostData").asBool(false);
    }

    void reloadAfterRenderProcessTermination(const std::string& fallbackUrl) override {
        if (auto b = client_->browser()) {
            auto host = b->GetHost();
            auto entry = host ? host->GetVisibleNavigationEntry() : nullptr;
            if (entry && entry->IsValid() && !entry->GetURL().empty()) {
                client_->armPendingMainFrameNavigation();
                b->Reload();
            } else if (!fallbackUrl.empty()) {
                client_->queueOrNavigate(fallbackUrl);
            }
        }
    }

    bool terminateUnresponsiveRenderer() override {
        return client_->terminateUnresponsiveRenderer();
    }

    void stop() override {
        client_->cancelPendingMainFrameNavigation(true);
        if (auto b = client_->browser()) b->StopLoad();
    }

    void resize(int widthPt, int heightPt, float scaleFactor) override {
        if (!client_->setViewport(widthPt, heightPt, scaleFactor)) return;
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

    void exitHTMLFullscreen() override {
        if (auto browser = client_->browser()) {
            if (auto host = browser->GetHost(); host && host->IsFullscreen()) {
                host->ExitFullscreen(true);
                return;
            }
        }
        executeJavaScriptInAllFrames(
            "if(document.fullscreenElement||document.webkitFullscreenElement){"
            "var fn=document.exitFullscreen||document.webkitExitFullscreen||document.webkitCancelFullScreen;"
            "if(typeof fn==='function'){var p=fn.call(document);if(p&&p.catch)p.catch(function(){});}}");
    }
    void prepareExitNativeFullscreen(bool applyImmediately = true) override {
        client_->prepareExitNativeFullscreen(applyImmediately);
    }

    bool consumeFrame(lg::Image& outImage) override {
        return client_->consumeFrame(outImage);
    }
    int lastPaintDirtyMinY() const override {
        std::lock_guard<std::mutex> lk(client_->mu_);
        return client_->consumedDirtyMinY_;
    }
    void setFrameObserver(FrameObserver observer) override {
        client_->setFrameObserver(std::move(observer));
    }
    void setFullscreenCursorObserver(std::function<void(int cefCursorType)> observer) override {
        client_->setFullscreenCursorObserver(std::move(observer));
    }
    bool copyCurrentFrameBGRA(std::vector<uint8_t>& outBgra, int& outWidthPx, int& outHeightPx) const override {
        return client_->copyCurrentFrameBGRA(outBgra, outWidthPx, outHeightPx);
    }
    void getDisplayedFrameSize(int& outWidthPx, int& outHeightPx) const override {
        client_->getDisplayedFrameSize(outWidthPx, outHeightPx);
    }
#if defined(__APPLE__)
    void captureLiveFrameFast(LiveFrameCallback done) override {
        if (client_->nativeContainer() != 0) {
            client_->requestNativeBackdropSnapshot(std::move(done), true);
            return;
        }
        if (done) done(nullptr, 0, 0);
    }
    bool hasNativeChildView() const override { return client_->nativeContainer() != 0; }
    uintptr_t nativeChildViewHandle() const override { return client_->nativeContainer(); }
    void setNativeTopContentInset(int topInsetPx, bool refractiveGlass) override {
        client_->setNativeTopContentInset(topInsetPx, refractiveGlass);
    }
    int nativeTopContentInset() const override { return client_->nativeTopInset(); }
    bool syncNativeChildView(uintptr_t hostWindowHandle, lg::Rect clipRect, lg::Rect frameRect,
                             bool visible, lg::Vec4 pageBg, float presentationScale) override {
        if (const auto c = client_->nativeContainer()) {
            const float bgR = pageBg.w > 0.f ? pageBg.x : 0.086f;
            const float bgG = pageBg.w > 0.f ? pageBg.y : 0.086f;
            const float bgB = pageBg.w > 0.f ? pageBg.z : 0.094f;
            return syncMacNativeTabContainer(c, hostWindowHandle,
                                             clipRect.x, clipRect.y, clipRect.w, clipRect.h,
                                             frameRect.x, frameRect.y, frameRect.w, frameRect.h, visible,
                                             bgR, bgG, bgB, presentationScale);
        }
        return false;
    }
#endif
    float framePixelStdDev() const override {
        return client_->frameStdDev();
    }
    bool sampleHeadingBandContrast(float& meanLum, float& maxLum, float& minLum) const override {
        return client_->sampleHeadingBandContrast(meanLum, maxLum, minLum);
    }

    void sendMouseMove(int x, int y, bool mouseLeave, uint32_t modifiers = 0) override {
        if (auto b = client_->browser()) {
#if defined(__APPLE__)
            if (hasNativeChildView() && b->GetHost()) {
                const int wy = y + client_->nativeTopInset();
                constexpr uint32_t kMouseMods =
                    CEF_EVENTFLAG_CAPS_LOCK_ON | CEF_EVENTFLAG_SHIFT_DOWN | CEF_EVENTFLAG_CONTROL_DOWN |
                    CEF_EVENTFLAG_ALT_DOWN | CEF_EVENTFLAG_LEFT_MOUSE_BUTTON | CEF_EVENTFLAG_MIDDLE_MOUSE_BUTTON |
                    CEF_EVENTFLAG_RIGHT_MOUSE_BUTTON | CEF_EVENTFLAG_COMMAND_DOWN | CEF_EVENTFLAG_NUM_LOCK_ON |
                    CEF_EVENTFLAG_BACK_MOUSE_BUTTON | CEF_EVENTFLAG_FORWARD_MOUSE_BUTTON;
                CefMouseInputEvent mev;
                mev.type = mouseLeave ? CEF_MOUSE_EVENT_LEAVE : CEF_MOUSE_EVENT_MOVE;
                mev.modifiers = modifiers & kMouseMods;
                mev.x = static_cast<float>(x);
                mev.y = static_cast<float>(wy);
                macScreenPointForBrowserPoint(client_->nativeContainer(), x, wy, mev.screen_x, mev.screen_y);
                if (mev.modifiers & CEF_EVENTFLAG_LEFT_MOUSE_BUTTON) mev.button = CEF_MOUSE_BUTTON_LEFT;
                else if (mev.modifiers & CEF_EVENTFLAG_RIGHT_MOUSE_BUTTON) mev.button = CEF_MOUSE_BUTTON_RIGHT;
                else if (mev.modifiers & CEF_EVENTFLAG_MIDDLE_MOUSE_BUTTON) mev.button = CEF_MOUSE_BUTTON_MIDDLE;
                else mev.button = CEF_MOUSE_BUTTON_NONE;
                mev.click_count = 0;
                mev.pointer_type = CEF_POINTER_TYPE_MOUSE;
                mev.pointer_id = INT32_MAX;
                b->GetHost()->SendMouseEvent(mev);
                return;
            }
#endif
            CefMouseEvent ev;
            ev.x = x;
            ev.y = y;
            ev.modifiers = modifiers;
            b->GetHost()->SendMouseMoveEvent(ev, mouseLeave);
        }
    }

    void sendMouseClick(int x, int y, int button, bool mouseUp, int clickCount, uint32_t modifiers = 0) override {
        if (auto b = client_->browser()) {
#if defined(__APPLE__)
            if (!mouseUp) {
                client_->resumeLayerTreeForInteraction();
            }
            if (hasNativeChildView() && b->GetHost()) {
                const int wy = y + client_->nativeTopInset();
                constexpr uint32_t kMouseMods =
                    CEF_EVENTFLAG_CAPS_LOCK_ON | CEF_EVENTFLAG_SHIFT_DOWN | CEF_EVENTFLAG_CONTROL_DOWN |
                    CEF_EVENTFLAG_ALT_DOWN | CEF_EVENTFLAG_LEFT_MOUSE_BUTTON | CEF_EVENTFLAG_MIDDLE_MOUSE_BUTTON |
                    CEF_EVENTFLAG_RIGHT_MOUSE_BUTTON | CEF_EVENTFLAG_COMMAND_DOWN | CEF_EVENTFLAG_NUM_LOCK_ON |
                    CEF_EVENTFLAG_BACK_MOUSE_BUTTON | CEF_EVENTFLAG_FORWARD_MOUSE_BUTTON;
                CefMouseInputEvent mev;
                mev.type = mouseUp ? CEF_MOUSE_EVENT_UP : CEF_MOUSE_EVENT_DOWN;
                mev.modifiers = modifiers & kMouseMods;
                mev.x = static_cast<float>(x);
                mev.y = static_cast<float>(wy);
                macScreenPointForBrowserPoint(client_->nativeContainer(), x, wy, mev.screen_x, mev.screen_y);
                cef_mouse_button_type_t btn = CEF_MOUSE_BUTTON_LEFT;
                uint32_t btnFlag = CEF_EVENTFLAG_LEFT_MOUSE_BUTTON;
                if (button == 1) { btn = CEF_MOUSE_BUTTON_RIGHT; btnFlag = CEF_EVENTFLAG_RIGHT_MOUSE_BUTTON; }
                else if (button == 2) { btn = CEF_MOUSE_BUTTON_MIDDLE; btnFlag = CEF_EVENTFLAG_MIDDLE_MOUSE_BUTTON; }
                if (!mouseUp) mev.modifiers |= btnFlag;
                else mev.modifiers &= ~btnFlag;
                mev.button = btn;
                mev.click_count = std::max(1, clickCount);
                mev.pointer_type = CEF_POINTER_TYPE_MOUSE;
                mev.pointer_id = INT32_MAX;
                b->GetHost()->SendMouseEvent(mev);
                return;
            }
#endif
            CefMouseEvent ev;
            ev.x = x;
            ev.y = y;
            ev.modifiers = modifiers;
            CefBrowserHost::MouseButtonType btn = MBT_LEFT;
            if (button == 1) btn = MBT_RIGHT;
            else if (button == 2) btn = MBT_MIDDLE;
            if (!mouseUp) {
                if (btn == MBT_LEFT) ev.modifiers |= EVENTFLAG_LEFT_MOUSE_BUTTON;
                else if (btn == MBT_MIDDLE) ev.modifiers |= EVENTFLAG_MIDDLE_MOUSE_BUTTON;
                else if (btn == MBT_RIGHT) ev.modifiers |= EVENTFLAG_RIGHT_MOUSE_BUTTON;
            }
            b->GetHost()->SendMouseClickEvent(ev, btn, mouseUp, std::max(1, clickCount));
        }
    }

    void sendMouseWheel(int x, int y, int deltaX, int deltaY) override {
        if (auto b = client_->browser()) {
            CefMouseEvent ev;
            ev.x = x;
            ev.y = y + (hasNativeChildView() ? client_->nativeTopInset() : 0);
            ev.modifiers = 0;
#if defined(__linux__)
            // While pinching, keep delivery immediate but own the wheel end.
            // A timer-generated scroll end can terminate the renderer mid-pinch.
            if (pinchActive_) {
                CefWheelInputEvent wheel;
                wheel.x = wheel.screen_x = x;
                wheel.y = wheel.screen_y = y;
                wheel.delta_x = deltaX;
                wheel.delta_y = deltaY;
                // Scrolling the visual viewport during a pinch must be
                // immediate. A smooth wheel animation can outlive that
                // viewport when the pinch crosses back through 1x.
                wheel.delta_units = CEF_GESTURE_SCROLL_PRECISE_PIXEL;
                wheel.phase = wheelPending_ ? CEF_WHEEL_PHASE_CHANGED : CEF_WHEEL_PHASE_BEGAN;
                wheelPending_ = true;
                b->GetHost()->SendWheelEvent(wheel);
                return;
            }
            wheelPending_ = true;
#endif
            b->GetHost()->SendMouseWheelEvent(ev, deltaX, deltaY);
        }
    }

    void sendTrackpadScroll(int x, int y, float dx, float dy, lg::ScrollPhase phase) override {
        using Phase = lg::ScrollPhase;
        auto browser = client_->browser();
        if (!browser) return;
        auto host = browser->GetHost();
        if (!host) return;
#ifdef __linux__
        if (phase == Phase::Began) finishWheel(host, x, y, CEF_GESTURE_SCROLL_PIXEL);
#endif
        const int wy = y + (hasNativeChildView() ? client_->nativeTopInset() : 0);
        CefWheelInputEvent wheel;
        wheel.x = float(x);
        wheel.y = float(wy);
#if defined(__APPLE__)
        // A reload discards Chromium's latched wheel target. Let the first
        // continuing delta begin delivery to the new document exactly once.
        if (client_->takeNativeReloadBoundary() && phase == Phase::Changed) directScroll_ = false;
        if (hasNativeChildView()) {
            macScreenPointForBrowserPoint(client_->nativeContainer(), x, wy, wheel.screen_x, wheel.screen_y);
        } else {
            wheel.screen_x = wheel.x;
            wheel.screen_y = wheel.y;
        }
#else
        wheel.screen_x = wheel.x;
        wheel.screen_y = wheel.y;
#endif
        wheel.delta_x = dx;
        wheel.delta_y = dy;
        wheel.delta_units = CEF_GESTURE_SCROLL_PRECISE_PIXEL;
        switch (phase) {
            case Phase::MayBegin:
                wheel.phase = CEF_WHEEL_PHASE_MAY_BEGIN;
                directScroll_ = true;
                break;
            case Phase::Began:
            case Phase::Changed:
                wheel.phase = phase == Phase::Began || !directScroll_
                    ? CEF_WHEEL_PHASE_BEGAN : CEF_WHEEL_PHASE_CHANGED;
                directScroll_ = true;
                break;
            case Phase::Ended:
            case Phase::Cancelled:
                if (!directScroll_ && !momentumScroll_) return;
                wheel.phase = phase == Phase::Ended ? CEF_WHEEL_PHASE_ENDED : CEF_WHEEL_PHASE_CANCELLED;
                directScroll_ = false;
                if (phase == Phase::Cancelled && momentumScroll_) {
                    wheel.momentum_phase = CEF_WHEEL_PHASE_ENDED;
                    momentumScroll_ = false;
                }
                break;
            case Phase::MomentumBegan:
            case Phase::MomentumChanged:
                wheel.momentum_phase = phase == Phase::MomentumBegan || !momentumScroll_
                    ? CEF_WHEEL_PHASE_BEGAN : CEF_WHEEL_PHASE_CHANGED;
                momentumScroll_ = true;
                break;
            case Phase::MomentumEnded:
                if (!momentumScroll_) return;
                wheel.momentum_phase = CEF_WHEEL_PHASE_ENDED;
                momentumScroll_ = false;
                break;
            case Phase::Unspecified:
                if (!dx && !dy) return;
                break;
        }
        host->SendWheelEvent(wheel);
    }

    void probeScrollState(int x, int y) override {
        if (auto b = client_->browser()) {
            auto frame = b->GetMainFrame();
            if (!frame || !frame->IsValid()) return;
            auto msg = CefProcessMessage::Create("sx.probe_point");
            msg->GetArgumentList()->SetInt(0, x);
            msg->GetArgumentList()->SetInt(1, y);
            frame->SendProcessMessage(PID_RENDERER, msg);
        }
    }

    void scrollToY(float y) override {
        if (auto b = client_->browser()) {
            auto frame = b->GetMainFrame();
            if (!frame || !frame->IsValid()) return;
            auto msg = CefProcessMessage::Create("sx.scroll_to");
            msg->GetArgumentList()->SetDouble(0, std::max(0.f, y));
            frame->SendProcessMessage(PID_RENDERER, msg);
        }
    }

    void sendKeyEvent(int keyCode, uint32_t charCode, bool isDown, uint32_t modifiers, int nativeKeyCode = 0) override {
        if (auto b = client_->browser()) {
#if defined(__APPLE__)
            if (isDown) {
                client_->resumeLayerTreeForInteraction();
            }
            if (hasNativeChildView() && b->GetHost()) {
                CefKeyboardInputEvent kev;
                if (buildMacCefKeyboardEvent(keyCode, charCode, modifiers, nativeKeyCode, isDown, &kev)) {
                    if (isDown) {
                        lastMacKeyDown_ = kev;
                        hasLastMacKeyDown_ = true;
                    }
                    b->GetHost()->SendKeyboardEvent(kev);
                    return;
                }
            }
#endif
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

    void sendKeyEventWithCommand(int keyCode, uint32_t charCode, uint32_t modifiers,
                                 const char* editCommand, int nativeKeyCode = 0) override {
        auto b = client_->browser();
        if (!b || !b->GetHost()) return;
        if (!editCommand || !*editCommand) {
            sendKeyEvent(keyCode, charCode, true, modifiers, nativeKeyCode);
            sendKeyEvent(keyCode, charCode, false, modifiers, nativeKeyCode);
            return;
        }
        // Convert CEF modifier bitmask to CDP Input.dispatchKeyEvent modifier bitmask:
        // Alt=1, Ctrl=2, Meta/Cmd=4, Shift=8.
        int cdpMods = 0;
        if (modifiers & EVENTFLAG_ALT_DOWN)     cdpMods |= 1;
        if (modifiers & EVENTFLAG_CONTROL_DOWN) cdpMods |= 2;
        if (modifiers & EVENTFLAG_COMMAND_DOWN) cdpMods |= 4;
        if (modifiers & EVENTFLAG_SHIFT_DOWN)   cdpMods |= 8;

        auto down = CefDictionaryValue::Create();
        down->SetString("type", "rawKeyDown");
        down->SetInt("modifiers", cdpMods);
        down->SetInt("windowsVirtualKeyCode", keyCode);
        down->SetInt("nativeVirtualKeyCode", (nativeKeyCode != 0) ? nativeKeyCode : keyCode);
        if (keyCode == 0x08)      { down->SetString("key", "Backspace");  down->SetString("code", "Backspace"); }
        else if (keyCode == 0x2E) { down->SetString("key", "Delete");     down->SetString("code", "Delete"); }
        else if (keyCode == 0x25) { down->SetString("key", "ArrowLeft");  down->SetString("code", "ArrowLeft"); }
        else if (keyCode == 0x27) { down->SetString("key", "ArrowRight"); down->SetString("code", "ArrowRight"); }
        else if (keyCode == 0x26) { down->SetString("key", "ArrowUp");    down->SetString("code", "ArrowUp"); }
        else if (keyCode == 0x28) { down->SetString("key", "ArrowDown");  down->SetString("code", "ArrowDown"); }
        auto cmds = CefListValue::Create();
        cmds->SetString(0, editCommand);
        down->SetList("commands", cmds);
        int id = b->GetHost()->ExecuteDevToolsMethod(0, "Input.dispatchKeyEvent", down);
        (void)id;

        auto up = CefDictionaryValue::Create();
        up->SetString("type", "keyUp");
        up->SetInt("modifiers", cdpMods);
        up->SetInt("windowsVirtualKeyCode", keyCode);
        up->SetInt("nativeVirtualKeyCode", (nativeKeyCode != 0) ? nativeKeyCode : keyCode);
        b->GetHost()->ExecuteDevToolsMethod(0, "Input.dispatchKeyEvent", up);
    }

    bool isEditableFocused() const override { return client_->isEditableFocused(); }

    void sendCharEvent(uint32_t charCode, uint32_t modifiers) override {
        if (auto b = client_->browser()) {
#if defined(__APPLE__)
            if (hasNativeChildView() && b->GetHost()) {
                if (charCode == 0 || charCode > 0x10FFFFu) return;
                constexpr uint32_t kKeyMods =
                    CEF_EVENTFLAG_CAPS_LOCK_ON | CEF_EVENTFLAG_SHIFT_DOWN | CEF_EVENTFLAG_CONTROL_DOWN |
                    CEF_EVENTFLAG_ALT_DOWN | CEF_EVENTFLAG_LEFT_MOUSE_BUTTON | CEF_EVENTFLAG_MIDDLE_MOUSE_BUTTON |
                    CEF_EVENTFLAG_RIGHT_MOUSE_BUTTON | CEF_EVENTFLAG_COMMAND_DOWN | CEF_EVENTFLAG_NUM_LOCK_ON |
                    CEF_EVENTFLAG_IS_KEY_PAD | CEF_EVENTFLAG_IS_LEFT | CEF_EVENTFLAG_IS_RIGHT |
                    CEF_EVENTFLAG_ALTGR_DOWN | CEF_EVENTFLAG_IS_REPEAT;
                CefKeyboardInputEvent cev = hasLastMacKeyDown_ ? lastMacKeyDown_ : CefKeyboardInputEvent{};
                cev.size = sizeof(cef_keyboard_input_event_t);
                cev.type = CEF_KEY_EVENT_CHAR;
                cev.modifiers = modifiers & kKeyMods;
                cev.timestamp = 0;
                cev.is_system_key = 0;
                cev.windows_key_code = static_cast<int>(charCode);
                cev.dom_key = (charCode == 0x0Du)
                    ? static_cast<uint32_t>(CEF_DOM_KEY_ENTER)
                    : (static_cast<uint32_t>(CEF_DOM_KEY_UNICODE_FLAG) | charCode);
                std::memset(cev.text, 0, sizeof(cev.text));
                if (charCode < 0x10000u) {
                    cev.text[0] = static_cast<char16_t>(charCode);
                } else {
                    const uint32_t u = charCode - 0x10000u;
                    cev.text[0] = static_cast<char16_t>(0xD800u | (u >> 10));
                    cev.text[1] = static_cast<char16_t>(0xDC00u | (u & 0x3FFu));
                }
                if (!hasLastMacKeyDown_) {
                    std::memcpy(cev.unmodified_text, cev.text, sizeof(cev.text));
                }
                b->GetHost()->SendKeyboardEvent(cev);
                return;
            }
#endif
            CefKeyEvent ev;
            ev.type = KEYEVENT_CHAR;
            ev.windows_key_code = static_cast<int>(charCode);
            ev.native_key_code = (charCode == 0x0Du) ? 36 : static_cast<int>(charCode);
            ev.character = static_cast<char16_t>(charCode);
            ev.unmodified_character = static_cast<char16_t>(charCode);
            ev.modifiers = modifiers;
            b->GetHost()->SendKeyEvent(ev);
#if defined(__APPLE__)
            if (ev.type != KEYEVENT_KEYUP) client_->resumeLayerTreeForInteraction();
#endif
        }
    }

    void dragTargetEnter(const lg::DragData& data, int x, int y, uint32_t allowedOps, uint32_t modifiers) override {
        auto b = client_->browser();
        if (!b || !b->GetHost()) return;
        // Only UpdateDragCursor can confirm that the renderer accepted this drag.
        client_->setCurrentDragOperation(lg::DragOperation::None);
        if (hasNativeChildView()) return;
        CefRefPtr<CefDragData> dd = CefDragData::Create();
        if (!dd) return;
        for (const auto& path : data.filePaths) {
            if (path.empty()) continue;
            std::string displayName = std::filesystem::path(path).filename().string();
            dd->AddFile(path, displayName);
        }
        if (!data.url.empty() && !data.isFile) {
            dd->SetLinkURL(data.url);
            if (!data.urlTitle.empty()) dd->SetLinkTitle(data.urlTitle);
        }
        if (!data.text.empty()) dd->SetFragmentText(data.text);
        if (!data.html.empty()) {
            dd->SetFragmentHtml(data.html);
            if (!data.htmlBaseUrl.empty()) dd->SetFragmentBaseURL(data.htmlBaseUrl);
        }
        dd->ResetFileContents();
        CefMouseEvent ev;
        ev.x = x;
        ev.y = y;
        ev.modifiers = modifiers;
        b->GetHost()->DragTargetDragEnter(dd, ev, SafariumCefClient::toCefDragOps(allowedOps));
    }

    void dragTargetOver(int x, int y, uint32_t allowedOps, uint32_t modifiers) override {
        auto b = client_->browser();
        if (!b || !b->GetHost() || hasNativeChildView()) return;
        CefMouseEvent ev;
        ev.x = x;
        ev.y = y;
        ev.modifiers = modifiers;
        b->GetHost()->DragTargetDragOver(ev, SafariumCefClient::toCefDragOps(allowedOps));
    }

    void dragTargetLeave() override {
        client_->setCurrentDragOperation(lg::DragOperation::None);
        if (!hasNativeChildView()) {
            if (auto b = client_->browser(); b && b->GetHost()) {
                b->GetHost()->DragTargetDragLeave();
            }
        }
    }

    void dragTargetDrop(int x, int y, uint32_t modifiers) override {
        auto b = client_->browser();
        if (!b || !b->GetHost()) return;
        if (!hasNativeChildView()) {
            CefMouseEvent ev;
            ev.x = x;
            ev.y = y;
            ev.modifiers = modifiers;
            b->GetHost()->DragTargetDrop(ev);
        }
        client_->setCurrentDragOperation(lg::DragOperation::None);
    }

    uint32_t currentDragOperation() const override {
        return client_->currentDragOperation();
    }

    void dragSourceEnded(int x, int y, uint32_t performedOp) override {
        if (auto b = client_->browser(); b && b->GetHost()) {
            const int wy = y + (hasNativeChildView() ? client_->nativeTopInset() : 0);
            b->GetHost()->DragSourceEndedAt(x, wy, SafariumCefClient::toCefDragOps(performedOp));
        }
    }

    void dragSourceSystemEnded() override {
        if (auto b = client_->browser(); b && b->GetHost()) {
            b->GetHost()->DragSourceSystemDragEnded();
        }
    }

    void requestPageInfo(const std::string& method, const Json& args, std::function<void(Json)> done,
                         RequestScope scope) override {
        auto b = client_->browser();
        if (!b || closed_) { done({}); return; }
        auto host = b->GetHost();
        if (method == "Safarium.getNavigationHistory") {
            CefRefPtr<HistorySnapshotVisitor> visitor = new HistorySnapshotVisitor();
            host->GetNavigationEntries(visitor, false);
            Json result = Json::object();
            result["entries"] = std::move(visitor->entries);
            result["currentIndex"] = Json(visitor->currentIndex);
            done(std::move(result));
            return;
        }
        if (!replies_) {
            replies_ = new PageReplies();
            registration_ = host->AddDevToolsMessageObserver(replies_);
        }
        auto params = CefDictionaryValue::Create();
        for (const auto& [key,value] : args.oval) {
            if (value.isBool()) params->SetBool(key,value.bval);
            else if (value.isNumber()) params->SetInt(key,value.asInt());
            else if (value.isString()) params->SetString(key,value.sval);
            else { done({}); return; }
        }
        int id = registration_ ? host->ExecuteDevToolsMethod(0,method,params) : 0;
        if (id > 0) replies_->add(id,std::move(done),scope);
        else done({});
    }
    void expirePageRequests() override {
        if (replies_) replies_->expire();
#if defined(__APPLE__)
        client_->expireNativeSnapshot();
#endif
    }

    void setPageScale(float scale) override {
        if (auto b = client_->browser()) {
            auto params = CefDictionaryValue::Create();
            params->SetDouble("pageScaleFactor",std::clamp(scale,1.f,5.f));
            // Request 1x explicitly too. Reset can leave the live viewport
            // magnified when a pinch crosses into the elastic region.
            b->GetHost()->ExecuteDevToolsMethod(0, "Emulation.setPageScaleFactor", params);
        }
    }

    void sendPinch(WebPinchPhase phase, float x, float y, float factor, WebPinchRoute route) override {
        auto browser = client_->browser();
        // Resetting all tabs also sends End to tabs that never began a pinch.
        if (!browser || closed_ || (phase == WebPinchPhase::End && !pinchActive_)) return;
        auto host = browser->GetHost();
        auto send = [&](cef_gesture_input_event_type_t type, float scale) {
            const float wy = y + (hasNativeChildView() ? float(client_->nativeTopInset()) : 0.f);
            CefGestureInputEvent event;
            event.size = sizeof(cef_gesture_input_event_t);
            event.type = type;
            event.x = event.screen_x = x;
            event.y = event.screen_y = wy;
#if defined(__APPLE__)
            if (hasNativeChildView()) {
                macScreenPointForBrowserPoint(client_->nativeContainer(), int(std::lround(x)),
                                              int(std::lround(wy)), event.screen_x, event.screen_y);
            }
#endif
            event.source_device = CEF_GESTURE_DEVICE_TOUCHPAD;
            event.primary_pointer_type = CEF_POINTER_TYPE_UNKNOWN;
            event.needs_wheel_event = pinchNeedsWheel_;
            if (type == CEF_GESTURE_EVENT_PINCH_UPDATE) {
                event.scale = scale;
                event.zoom_disabled = !pinchReachedZoomThreshold_;
            }
            host->SendGestureEvent(event);
        };
        if (phase == WebPinchPhase::End) {
            send(CEF_GESTURE_EVENT_PINCH_END, 1);
            pinchActive_ = false;
#if defined(__linux__)
            finishWheel(host, x, y, CEF_GESTURE_SCROLL_PRECISE_PIXEL);
#endif
            client_->setPinchInteractionActive(false);
            if (hasNativeChildView()) client_->requestBackgroundSnapshot();
            return;
        }
        if (!pinchActive_) {
#if defined(__linux__)
            // End any preceding unphased wheel stream before starting pinch.
            finishWheel(host, x, y, CEF_GESTURE_SCROLL_PIXEL);
#endif
            client_->setPinchInteractionActive(true);
            // Keep begin, updates and end on one route even when zooming
            // changes the element under the pointer.
            pinchNeedsWheel_ = route != WebPinchRoute::Direct;
            pinchReachedZoomThreshold_ = route != WebPinchRoute::PageHandled;
            pinchUnusedAmount_ = 1.f;
            send(CEF_GESTURE_EVENT_PINCH_BEGIN, 1);
            pinchActive_ = true;
        } else if (route == WebPinchRoute::Direct && pinchNeedsWheel_) {
            // Crossing from overshoot back into compositor zoom must not stall
            // waiting on main-thread wheel ACKs from an earlier WheelFirst begin.
            pinchNeedsWheel_ = false;
            pinchReachedZoomThreshold_ = true;
        }
        if (phase == WebPinchPhase::Update && factor > 0 && factor != 1) {
            if (!pinchReachedZoomThreshold_) {
                pinchUnusedAmount_ *= factor;
                if (pinchUnusedAmount_ < .667f || pinchUnusedAmount_ > 1.5f)
                    pinchReachedZoomThreshold_ = true;
            }
            send(CEF_GESTURE_EVENT_PINCH_UPDATE, factor);
        }
    }

    void setZoomFactor(float zoomFactor) override {
        if (auto b = client_->browser()) {
            float z = std::clamp(zoomFactor, 0.25f, 5.0f);
            const double cefZoom = std::log(static_cast<double>(z)) / std::log(1.2);
            auto host = b->GetHost();
            if (!host || (CefCurrentlyOn(TID_UI) && std::abs(host->GetZoomLevel() - cefZoom) < .0001)) return;
            host->SetZoomLevel(cefZoom);
#if defined(__APPLE__)
            if (hasNativeChildView()) {
                host->NotifyScreenInfoChanged();
                host->WasResized();
                client_->pushNativeTopContentInset(b);
                if (!client_->isNavigationBusy())
                    client_->scheduleNativeZoomSnapshot();
                return;
            }
#endif
            host->Invalidate(PET_VIEW);
        }
    }

    void setColorScheme(bool dark) override {
        client_->applyColorScheme(client_->browser(), dark);
    }

    void clearDevToolsOverlay() override {
        suppressViewportOverlay_ = true;
        if (devTools_) devTools_->close();
        if (auto b = client_->browser()) {
            if (auto host = b->GetHost()) {
                CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
                params->SetBool("show", false);
                host->ExecuteDevToolsMethod(0, "Overlay.enable", nullptr);
                host->ExecuteDevToolsMethod(0, "Overlay.setShowViewportSizeOnResize", params);
                host->ExecuteDevToolsMethod(0, "Overlay.hideHighlight", nullptr);
                host->ExecuteDevToolsMethod(0, "Overlay.disable", nullptr);
                if (!devTools_) host->CloseDevTools();
                host->Invalidate(PET_VIEW);
            }
        }
    }

    void setAudioMuted(bool muted) override {
        client_->setAudioMuted(muted);
    }

    bool isAudioMuted() const override {
        return client_->isAudioMuted();
    }

    void setTabActive(bool active) override {
        client_->setTabActive(active);
    }

    void setHostWindowOccluded(bool occluded) override {
        client_->setHostWindowOccluded(occluded);
    }

    bool hasEverBeenActivated() const override {
        return client_->hasEverBeenActivated();
    }

    bool isBrowserReady() const override {
        return client_->browser() != nullptr;
    }

    void requestBackgroundSnapshot() override {
        client_->requestBackgroundSnapshot();
    }

    void releaseCachedFrame() override {
        client_->releaseCachedFrame();
    }

    void setLiveBackdropStreaming(bool active) override {
#if defined(__APPLE__)
        client_->setLiveBackdropStreaming(active);
#else
        (void)active;
#endif
    }

    PagePrivacy pagePrivacy() const override { return client_->pagePrivacy(); }

    void printPage() override {
        if (auto b = client_->browser()) b->GetHost()->Print();
    }

    void viewPageSource() override {
        if (auto browser = client_->browser())
            if (auto frame = browser->GetMainFrame()) frame->ViewSource();
    }

    void getPageSource(std::function<void(std::string)> completion) override {
        class SourceVisitor final : public CefStringVisitor {
        public:
            explicit SourceVisitor(std::function<void(std::string)> callback) : callback_(std::move(callback)) {}
            void Visit(const CefString& source) override { if (callback_) callback_(source.ToString()); }
        private:
            std::function<void(std::string)> callback_;
            IMPLEMENT_REFCOUNTING(SourceVisitor);
        };
        if (auto browser = client_->browser()) {
            if (auto frame = browser->GetMainFrame()) {
                frame->GetSource(new SourceVisitor(std::move(completion)));
                return;
            }
        }
        if (completion) completion({});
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
        if (auto b = client_->browser()) {
            if (auto f = b->GetFocusedFrame() ? b->GetFocusedFrame() : b->GetMainFrame()) f->Copy();
        }
    }

    void pasteClipboard() override {
        if (auto b = client_->browser()) {
            if (auto f = b->GetFocusedFrame() ? b->GetFocusedFrame() : b->GetMainFrame()) f->Paste();
        }
    }

    void pasteAndMatchStyle() override {
        if (auto b = client_->browser(); b && b->GetHost()) {
            const std::string plain = lg::getClipboardText();
            if (!plain.empty()) {
                CefRefPtr<CefDictionaryValue> params = CefDictionaryValue::Create();
                params->SetString("text", plain);
                b->GetHost()->ExecuteDevToolsMethod(0, "Input.insertText", params);
                return;
            }
            if (auto f = b->GetFocusedFrame() ? b->GetFocusedFrame() : b->GetMainFrame()) f->Paste();
        }
    }

    void copyImageAt(int x, int y, const std::string& sourceUrl = {}) override {
        auto b = client_->browser();
        if (!b || !b->GetHost()) return;
#if defined(__APPLE__)
        if (!sourceUrl.empty()) {
            class CopyImageCallback final : public CefDownloadImageCallback {
            public:
                void OnDownloadImageFinished(const CefString&, int, CefRefPtr<CefImage> image) override {
                    if (!image || image->IsEmpty()) return;
                    int w = 0, h = 0;
                    auto png = image->GetAsPNG(1.0f, true, w, h);
                    if (!png || !png->GetSize()) png = image->GetAsPNG(2.0f, true, w, h);
                    if (!png || !png->GetSize()) return;
                    std::vector<uint8_t> bytes(png->GetSize());
                    png->GetData(bytes.data(), bytes.size(), 0);
                    copyImagePngToMacPasteboard(bytes.data(), bytes.size());
                }
                IMPLEMENT_REFCOUNTING(CopyImageCallback);
            };
            b->GetHost()->DownloadImage(sourceUrl, false, 0, false, new CopyImageCallback());
            return;
        }
#endif
        auto f = b->GetFocusedFrame() ? b->GetFocusedFrame() : b->GetMainFrame();
        if (!f) return;
        char js[640];
        std::snprintf(js, sizeof(js),
            "(async()=>{try{const el=document.elementFromPoint(%d,%d);"
            "const img=el&&(el.tagName==='IMG'?el:el.closest&&el.closest('img'));"
            "const src=img&&(img.currentSrc||img.src);if(!src)return;"
            "const r=await fetch(src);const b=await r.blob();"
            "let png=b;if(b.type!=='image/png'){const bmp=await createImageBitmap(b);"
            "const c=document.createElement('canvas');c.width=bmp.width;c.height=bmp.height;"
            "c.getContext('2d').drawImage(bmp,0,0);png=await new Promise(res=>c.toBlob(res,'image/png'));}"
            "if(png&&navigator.clipboard&&window.ClipboardItem)"
            "await navigator.clipboard.write([new ClipboardItem({'image/png':png})]);}catch(_){}})();", x, y);
        f->ExecuteJavaScript(js, f->GetURL(), 0);
    }

    void executeContextMenuCommand(int commandId) override {
        client_->executeContextMenuCommand(commandId);
    }

    void cancelContextMenu() override {
        client_->cancelContextMenu();
    }

    void cutSelection() override {
        if (auto b = client_->browser()) {
            if (auto f = b->GetFocusedFrame() ? b->GetFocusedFrame() : b->GetMainFrame()) f->Cut();
        }
    }

    void selectAll() override {
        if (auto b = client_->browser()) {
            if (auto f = b->GetFocusedFrame() ? b->GetFocusedFrame() : b->GetMainFrame()) f->SelectAll();
        }
    }

    void undo() override {
        if (auto b = client_->browser()) {
            if (auto f = b->GetFocusedFrame() ? b->GetFocusedFrame() : b->GetMainFrame()) f->Undo();
        }
    }

    void redo() override {
        if (auto b = client_->browser()) {
            if (auto f = b->GetFocusedFrame() ? b->GetFocusedFrame() : b->GetMainFrame()) f->Redo();
        }
    }

    bool showDevTools(int inspectX, int inspectY, DevToolsDock dock) override {
        auto browser = client_->browser();
        if (!browser || !browser->GetHost()) return false;
        auto host = browser->GetHost();
        if (devTools_ && devTools_->closing() && !devTools_->closed()) return false;
        CefWindowInfo window;
#ifdef _WIN32
        window.SetAsPopup(nullptr, "Web Inspector");
        window.style = WS_POPUP | WS_THICKFRAME | WS_CLIPSIBLINGS | WS_CLIPCHILDREN;
#endif
        window.runtime_style = CEF_RUNTIME_STYLE_CHROME;
        CefBrowserSettings settings;
        CefPoint point(inspectX, inspectY);
        if (host->HasDevTools()) {
            if (!devTools_ || devTools_->closed()) return false;
            host->ShowDevTools(window, devTools_, settings, point);
            devTools_->activate();
            return true;
        }
        if (devTools_ && !devTools_->closed()) return true;
        bool disableCache = false;
        {
            auto& cfg = engineConfig();
            std::lock_guard lock(cfg.mu);
            disableCache = cfg.settings.devDisableCache;
        }
        devTools_ = new NativeDevToolsClient(client_, browser, dock, disableCache);
        suppressViewportOverlay_ = false;
        host->ShowDevTools(window, devTools_, settings, point);
        return true;
    }

    bool devToolsReady() const override { return devTools_ && devTools_->presented(); }
    bool devToolsFocused() const override { return devTools_ && devTools_->focused(); }

    void layoutDevTools(DevToolsDock dock, uintptr_t owner, lg::Rect bounds, bool visible) override {
        if (devTools_) devTools_->layout(dock, owner, bounds, visible);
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

    void executeJavaScriptInAllFrames(const std::string& code) override {
        if (auto b = client_->browser()) {
            std::vector<CefString> identifiers;
            b->GetFrameIdentifiers(identifiers);
            for (const auto& id : identifiers) {
                auto frame = b->GetFrameByIdentifier(id);
                if (frame && frame->IsValid()) frame->ExecuteJavaScript(code, frame->GetURL(), 0);
            }
        }
    }

    bool hasPlayableVideo() const override {
        return client_->hasPlayableVideo();
    }

    void setPictureInPictureActive(bool active) override {
        client_->setPictureInPictureActive(active);
    }

    void enterPictureInPicture(std::optional<lg::Vec2> point = {}) override {
        auto b = client_->browser();
        if (!b) return;
        std::string js;
        if (point) {
            js = "window.__sxPip && window.__sxPip.enterAtPoint(" +
                 std::to_string(point->x) + "," + std::to_string(point->y) + ");";
        } else {
            js = "window.__sxPip && window.__sxPip.enterFromBrowser();";
        }
        if (auto f = client_->resolvePipFrame(b); f && f->IsValid()) {
            f->ExecuteJavaScript(js, f->GetURL(), 0);
        } else {
            executeJavaScriptInAllFrames(js);
        }
    }

    void exitPictureInPicture(bool pauseVideo = false) override {
        executeJavaScriptInAllFrames(
            std::string("window.__sxPip && window.__sxPip.exitFromBrowser(") +
            (pauseVideo ? "true" : "false") + ");");
    }

    void togglePictureInPicturePlay() override {
        executeJavaScriptInAllFrames("window.__sxPip && window.__sxPip.togglePlay();");
    }

    void seekPictureInPictureRelative(double deltaSeconds) override {
        executeJavaScriptInAllFrames("window.__sxPip && window.__sxPip.seekRelative(" +
                                     std::to_string(deltaSeconds) + ");");
    }

    void seekPictureInPictureAbsolute(double targetSeconds) override {
        executeJavaScriptInAllFrames("window.__sxPip && window.__sxPip.seekAbsolute(" +
                                     std::to_string(targetSeconds) + ");");
    }

    void setPictureInPictureTargetSize(int widthPx, int heightPx) override {
        executeJavaScriptInAllFrames("window.__sxPip && window.__sxPip.setTargetSize(" +
                                     std::to_string(widthPx) + "," + std::to_string(heightPx) + ");");
    }

    void startDownload(const std::string& url, WebDownloadOptions options) override {
        client_->startDownload(url, options);
    }

    void setFocus(bool focused) override {
        if (auto b = client_->browser()) {
            if (auto h = b->GetHost()) {
#if defined(__APPLE__)
                if (hasNativeChildView()) {
                    auto fp = CefDictionaryValue::Create();
                    setMacNativeTabWebFocus(client_->nativeContainer(), focused);
                    fp->SetBool("enabled", focused);
                    h->ExecuteDevToolsMethod(0, "Emulation.setFocusEmulationEnabled", fp);
                }
#endif
                h->SetFocus(focused);
            }
        }
    }

    void close() override {
        if (closed_) return;
        closed_ = true;
        if (devTools_) devTools_->close();
        if (replies_) replies_->clear();
        registration_ = nullptr;
        client_->detachCallbacks();
        if (auto b = client_->browser()) {
            if (auto h = b->GetHost()) {
#if defined(__APPLE__)
                if (client_->nativeContainer() != 0) {
                    detachMacNativeTabContainerFromWindow(client_->nativeContainer(),
                                                          static_cast<void*>(h->GetWindowHandle()));
                }
#endif
                h->CloseBrowser(true);
            }
        }
    }

private:
#if defined(__APPLE__)
    CefKeyboardInputEvent lastMacKeyDown_{};
    bool hasLastMacKeyDown_ = false;
#endif
    bool directScroll_ = false;
    bool momentumScroll_ = false;
    CefRefPtr<SafariumCefClient> client_;
    CefRefPtr<NativeDevToolsClient> devTools_;
    CefRefPtr<PageReplies> replies_;
    CefRefPtr<CefRegistration> registration_;
    bool closed_ = false;
    bool suppressViewportOverlay_ = false;
#if defined(__linux__)
    bool wheelPending_ = false;
    void finishWheel(const CefRefPtr<CefBrowserHost>& host, float x, float y, cef_gesture_scroll_units_t units) {
        if (!std::exchange(wheelPending_, false)) return;
        CefWheelInputEvent end;
        end.x = end.screen_x = x;
        end.y = end.screen_y = y;
        end.phase = CEF_WHEEL_PHASE_ENDED;
        // Without BLOCKED, Chromium can defer the end awaiting momentum.
        end.momentum_phase = CEF_WHEEL_PHASE_BLOCKED;
        end.delta_units = units;
        host->SendWheelEvent(end);
    }
#endif
    bool pinchActive_ = false;
    bool pinchNeedsWheel_ = true;
    bool pinchReachedZoomThreshold_ = false;
    float pinchUnusedAmount_ = 1.f;
};

} // namespace

#if defined(__APPLE__) && defined(SAFARIUM_HEADLESS_TESTS)
bool macWatchingNativePaintsForTesting(const WebTab& tab) {
    return dynamic_cast<const CefWebTab&>(tab).layerTreeEnabledForTesting();
}
#endif

const std::string& readerFontScript() {
    static const auto fonts = installPageFont("SafariumReader", safarium::embedded_font::NotoSerif_Variable_ttf, "100 900");
    return fonts;
}

int WebEngine::executeSubprocess(int argc, char** argv, void* sandbox) {
#if defined(_WIN32)
    auto cmd = CefCommandLine::CreateCommandLine();
    cmd->InitFromString(GetCommandLineW());
    initRenderPrivacyFromCommandLine(cmd);
    CefMainArgs mainArgs(GetModuleHandle(nullptr));
    CefRefPtr<CefApp> app = makeCefRenderApp();
    return CefExecuteProcess(mainArgs, app, sandbox);
#elif !defined(__APPLE__)
    auto cmd = CefCommandLine::CreateCommandLine();
    cmd->InitFromArgv(argc, argv);
    initRenderPrivacyFromCommandLine(cmd);
    CefMainArgs mainArgs(argc, argv);
    CefRefPtr<CefApp> app = makeCefRenderApp();
    return CefExecuteProcess(mainArgs, app, sandbox);
#else
    (void)argc; (void)argv; (void)sandbox;
    return -1;
#endif
}

lg::Image WebEngine::decodeFavicon(const std::vector<uint8_t>& png, bool& needsLightBacking, TouchArtwork* artwork) const {
    needsLightBacking = false;
    if (!isAvailable()) return lg::loadImage(png);
    auto image = CefImage::CreateImage();
    if (!image || !image->AddPNG(1.f, png.data(), png.size())) return {};
    int w = 0, h = 0;
    auto bitmap = image->GetAsBitmap(1.f, CEF_COLOR_TYPE_RGBA_8888, CEF_ALPHA_TYPE_PREMULTIPLIED, w, h);
    if (!bitmap || w <= 0 || h <= 0 || bitmap->GetSize() != size_t(w) * h * 4) return {};
    std::vector<uint8_t> pixels(bitmap->GetSize());
    if (bitmap->GetData(pixels.data(), pixels.size(), 0) != pixels.size()) return {};

    if (artwork) *artwork = analyzeTouchArtwork(pixels, w, h);
    // Only dark neutral silhouettes are eligible for a light variant.
    const int cols = std::min(16, w), rows = std::min(16, h);
    if (cols >= 4 && rows >= 4) {
        int transparent = 0, opaque = 0, dark = 0, colored = 0;
        for (int y = 0; y < rows; ++y) {
            const int sy = (2 * y + 1) * h / (2 * rows);
            for (int x = 0; x < cols; ++x) {
                const int sx = (2 * x + 1) * w / (2 * cols);
                const auto* p = pixels.data() + (size_t(sy) * w + sx) * 4;
                if (p[3] < 20) ++transparent;
                if (p[3] <= 120) continue;
                ++opaque;
                const int luma = (p[0] + p[1] + p[2]) / 3;
                if (std::max({p[0],p[1],p[2]}) - std::min({p[0],p[1],p[2]}) >= 28) ++colored;
                else if (luma < 75) ++dark;
            }
        }
        needsLightBacking = transparent > rows * cols / 4 && opaque && !colored && dark > .65 * opaque;
    }
    return lg::Image::fromPixels(w, h, pixels, lg::PixelFormat::PremultipliedRGBA8);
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
        sx::privacy::SXPrivacyEngine::Shared().UpdatePolicy(buildPolicySnapshot(cfg.settings));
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

#if defined(_WIN32)
    // Sandboxed renderer processes load only the helper's CEF DLL. The main
    // application's graphics and platform libraries must stay in the browser process.
    std::vector<wchar_t> executable(32768);
    const DWORD length = GetModuleFileNameW(nullptr, executable.data(),
                                            static_cast<DWORD>(executable.size()));
    if (length == 0 || length >= executable.size()) return false;
    auto helper = std::filesystem::path(executable.data()).parent_path() / "SafariumHelper.exe";
    if (!std::filesystem::is_regular_file(helper)) {
        std::fprintf(stderr, "[SafariumCPP] CEF sandbox helper is missing.\n");
        return false;
    }
    CefString(&settings.browser_subprocess_path).FromWString(helper.wstring());
#elif defined(__APPLE__)
    uint32_t length = 0;
    _NSGetExecutablePath(nullptr, &length);
    std::vector<char> path(length);
    if (_NSGetExecutablePath(path.data(), &length) != 0) return false;
    const auto bin = std::filesystem::canonical(path.data()).parent_path();
    // Standalone live tests use the app built alongside the test executable.
    const std::string bundleDir = (bin.filename() == "MacOS" && bin.parent_path().filename() == "Contents"
        ? bin.parent_path().parent_path() : bin / "Safarium.app").string();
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
    installCefApplicationProtocolHooks();
    registerNativeSurfaceDownscaler(&downscaleMacNativeSurfaceRGBA);
    extensions::configure(BrowserSettingsStore::appSupportDir() + "/Profile");
    CefString(&settings.main_bundle_path).FromString(bundleDir);
    CefString(&settings.framework_dir_path).FromString(frameworkDir);
    CefString(&settings.browser_subprocess_path).FromString(helperBin);
#endif

    // CEF compares profile parents using native separators. Mixed separators
    // on Windows can create a directory but leave the context in memory.
    auto profileDir = std::filesystem::path(BrowserSettingsStore::appSupportDir()) / "ProfileCPP";
    profileDir.make_preferred();
    std::error_code ec;
    std::filesystem::create_directories(profileDir, ec);
    if (!site_storage::resume(profileDir))
        std::fprintf(stderr, "[SafariumCPP] Site storage removal is pending. Close other windows and restart to retry.\n");

    CefString(&settings.root_cache_path) = profileDir.native();
    CefString(&settings.cache_path) = profileDir.native();
    {
        std::lock_guard lock(engineConfig().mu);
        engineConfig().rootCachePath = profileDir;
    }

    CefRefPtr<SafariumCefApp> app = new SafariumCefApp();
#ifdef _WIN32
    MSG message{};
    PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    messagePumpThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    chromeWindowHook = SetWindowsHookExW(WH_CBT, chromeWindowCreationHook, nullptr, GetCurrentThreadId());
    chromeWindowMessageHook = SetWindowsHookExW(WH_CALLWNDPROC, chromeWindowMessages, nullptr, GetCurrentThreadId());
    if (!chromeWindowHook || !chromeWindowMessageHook) {
        std::fprintf(stderr, "[SafariumCPP] Could not enforce native browser window ownership.\n");
        std::exit(EXIT_FAILURE);
    }
#endif
    if (!CefInitialize(mainArgs, settings, app, sandbox)) {
#ifdef _WIN32
        messagePumpThread.store(0, std::memory_order_relaxed);
#endif
        // CEF requires immediate exit on a failed or singleton-notified
        // initialization. A relaunch is already handled by the native app.
        const int exitCode = CefGetExitCode();
        if (exitCode != CEF_RESULT_CODE_NORMAL_EXIT_PROCESS_NOTIFIED &&
            exitCode != CEF_RESULT_CODE_NORMAL_EXIT)
            std::fprintf(stderr, "[SafariumCPP] CefInitialize failed (%d).\n", exitCode);
        std::exit(exitCode);
    }

    initialized_ = true;
#ifdef __APPLE__
    macPumpActive.store(true, std::memory_order_release);
#endif
    applySettings(engineConfig().settings);
#ifdef __APPLE__
    extensions::ready();
    scheduleMacMessagePumpWork(0);
#endif
    return true;
}

void WebEngine::shutdown() {
    if (!initialized_) return;
#ifdef __APPLE__
    macPumpActive.store(false, std::memory_order_release);
    cancelMacPumpTimer();
#endif
#ifdef _WIN32
    messagePumpThread.store(0, std::memory_order_relaxed);
#endif
    sessionPermissions.clear();
#ifdef __APPLE__
    extensions::shutdown();
#else
    if (extensionAdmin) extensionAdmin->shutdown();
#endif
    {
        std::lock_guard lock(engineConfig().mu);
        engineConfig().privateContext = {};
        engineConfig().profileContexts.clear();
    }
    // SafariumEngineBridge: finish asynchronous closes before calling CefShutdown.
    // Pump here instead of re-entering the browser loop during a tab mutation.
    auto drain = [](int milliseconds) {
        CefDoMessageLoopWork();
#ifdef __APPLE__
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, milliseconds / 1000.0, false);
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
#endif
    };
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    auto closing = [] {
#ifdef __APPLE__
        if (extensions::closingBrowsers()) return true;
#endif
        return outstandingBrowsers.load() > 0;
    };
    while (closing() && std::chrono::steady_clock::now() < deadline) drain(10);
    for (int i = 0; i < 5; ++i) drain(5);
    initialized_ = false;
    if (int remaining = outstandingBrowsers.load(); closing()) {
        std::fprintf(stderr, "[SafariumCPP] Skipping CefShutdown with %d browser(s) still closing.\n", remaining);
        return;
    }
#ifndef __APPLE__
    extensionAdmin = nullptr;
#endif
    CefShutdown();
    if (!engineConfig().retiredProfiles.empty() && !ProfileStore().finishPendingDeletions())
        std::fprintf(stderr, "[SafariumCPP] Profile removal is pending. Restart to retry.\n");
#ifdef _WIN32
    UnhookWindowsHookEx(chromeWindowHook);
    UnhookWindowsHookEx(chromeWindowMessageHook);
    chromeWindowHook = nullptr;
    chromeWindowMessageHook = nullptr;
#endif
#if defined(__APPLE__)
    if (libraryLoaded_) {
        cef_unload_library();
        libraryLoaded_ = false;
    }
#endif
}

void WebEngine::pumpMessageLoop() {
    if (!initialized_) return;
    static bool pumping = false;
    if (pumping) {
        immediatePumpPending.store(true, std::memory_order_release);
        return;
    }
#ifdef __APPLE__
    cancelMacPumpTimer();
#endif
    pumping = true;
    // Drain chained compositor IPC in the source runtime's 4 ms / 6 slice
    // budget. Platform timers wake the loop for compositor deadlines.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
    int slices = 0;
    do {
        immediatePumpPending.store(false, std::memory_order_release);
        CefDoMessageLoopWork();
        ++slices;
    } while (immediatePumpPending.load(std::memory_order_acquire) && slices < 6 &&
             std::chrono::steady_clock::now() < deadline);
    pumping = false;
#ifdef __APPLE__
    if (macPumpActive.load(std::memory_order_acquire)) {
        if (immediatePumpPending.load(std::memory_order_acquire)) {
            scheduleMacMessagePumpWork(0);
        } else if (outstandingBrowsers.load(std::memory_order_relaxed) > 0) {
            bool hasTimer = false;
            {
                std::lock_guard<std::mutex> lk(macTimerMutex);
                hasTimer = (macPumpTimer != nullptr && CFRunLoopTimerIsValid(macPumpTimer));
            }
            if (!hasTimer) scheduleMacMessagePumpWork(10000);
        }
    }
#else
    if (extensionAdmin) extensionAdmin->advance();
#endif
}

void WebEngine::loadUnpackedExtension(const std::string& directory, ExtensionCompletion done) {
    std::error_code ec;
    auto path = std::filesystem::path(std::u8string(directory.begin(), directory.end()));
    if (!initialized_ || !std::filesystem::is_regular_file(path / "manifest.json", ec)) {
        if (done) done(false, "Selected folder does not contain manifest.json");
        return;
    }
#ifdef __APPLE__
    extensions::perform(extensions::Operation::Load, directory, true, std::move(done));
#else
    if (!extensionAdmin) extensionAdmin = new ExtensionAdminClient();
    extensionAdmin->enqueue(ExtensionAdminClient::Operation::Load, directory, true, std::move(done));
#endif
}

void WebEngine::setExtensionEnabled(const std::string& id, bool enabled, ExtensionCompletion done) {
    if (!initialized_ || (id.size() != 32 || id.find_first_not_of("abcdefghijklmnop") != std::string::npos)) { if (done) done(false, "Invalid extension ID."); return; }
#ifdef __APPLE__
    extensions::perform(extensions::Operation::Enable, id, enabled, std::move(done));
#else
    if (!extensionAdmin) extensionAdmin = new ExtensionAdminClient();
    extensionAdmin->enqueue(ExtensionAdminClient::Operation::Enable, id, enabled, std::move(done));
#endif
}

void WebEngine::setExtensionPrivateAccess(const std::string& id, bool enabled, ExtensionCompletion done) {
    if (!initialized_ || (id.size() != 32 || id.find_first_not_of("abcdefghijklmnop") != std::string::npos)) { if (done) done(false, "Invalid extension ID."); return; }
#ifdef __APPLE__
    extensions::perform(extensions::Operation::PrivateAccess, id, enabled, std::move(done));
#else
    if (!extensionAdmin) extensionAdmin = new ExtensionAdminClient();
    extensionAdmin->enqueue(ExtensionAdminClient::Operation::PrivateAccess, id, enabled, std::move(done));
#endif
}

void WebEngine::extensionDetails(const std::string& id, const std::string& access,
                                 const std::vector<std::pair<std::string, std::string>>& bindings, ExtensionCompletion done,
                                 const std::string& host) {
    if (!initialized_ || id.size() != 32 || id.find_first_not_of("abcdefghijklmnop") != std::string::npos ||
        (!host.empty() && !DescribedExtension::isValidHost(host)) ||
        (!access.empty() && access != "ON_CLICK" && access != "ON_ALL_SITES")) {
        if (done) done(false, "Extension settings unavailable.");
        return;
    }
    Json request = Json::object();
    request["id"] = id;
    request["access"] = access;
    request["host"] = host;
    request["bindings"] = Json::array();
    for (const auto& [command, key] : bindings) {
        Json pair = Json::array();
        pair.push(command);
#ifdef __APPLE__
        // Manifest Ctrl means Command on macOS. developerPrivate expects the
        // literal accelerator, where Ctrl instead denotes the Control key.
        std::string accelerator;
        for (size_t begin = 0; begin < key.size();) {
            const auto end = key.find('+', begin);
            const auto part = key.substr(begin, end - begin);
            if (begin) accelerator += '+';
            accelerator += part == "Ctrl" ? "Command" : part == "MacCtrl" ? "Ctrl" : part;
            if (end == std::string::npos) break;
            begin = end + 1;
        }
        pair.push(accelerator);
#else
        pair.push(key);
#endif
        request["bindings"].push(std::move(pair));
    }
    auto argument = Json::escape(request.dump(0), true);
#ifdef __APPLE__
    extensions::perform(extensions::Operation::Details, argument, false, std::move(done));
#else
    if (!extensionAdmin) extensionAdmin = new ExtensionAdminClient();
    extensionAdmin->enqueue(ExtensionAdminClient::Operation::Details, std::move(argument), false, std::move(done));
#endif
}

void WebEngine::uninstallExtension(const std::string& id, ExtensionCompletion done) {
    if (!initialized_ || (id.size() != 32 || id.find_first_not_of("abcdefghijklmnop") != std::string::npos)) { if (done) done(false, "Invalid extension ID."); return; }
#ifdef __APPLE__
    extensions::perform(extensions::Operation::Uninstall, id, false, std::move(done));
#else
    if (!extensionAdmin) extensionAdmin = new ExtensionAdminClient();
    extensionAdmin->enqueue(ExtensionAdminClient::Operation::Uninstall, id, false, std::move(done));
#endif
}

void WebEngine::removeDescribedExtension(const std::string& id, ExtensionCompletion done) {
    if (!initialized_ || (id.size() != 32 || id.find_first_not_of("abcdefghijklmnop") != std::string::npos)) { if (done) done(false, "Invalid extension ID."); return; }
#ifdef __APPLE__
    extensions::perform(extensions::Operation::RemoveDescribed, id, false, std::move(done));
#else
    setExtensionEnabled(id, false, std::move(done));
#endif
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

static void applyPreferences(CefRefPtr<CefRequestContext> context, const BrowserSettingsData& s, bool isPrivate) {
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
    set("net.network_prediction_options", isPrivate ? 2 : 0);
    set("extensions.ui.developer_mode", s.devAllowUnsigned);
    set("safebrowsing.enabled", s.fraudulentWebsiteWarning);
    set("webkit.webprefs.minimum_font_size", s.minFontEnabled ? BrowserSettingsData::fontSizes[s.minFontSize] : 0);
    set("webkit.webprefs.tabs_to_links", s.tabHighlightsAll);
    set("enable_do_not_track", s.preventCrossSiteTracking);
    set("webkit.webprefs.javascript_enabled", s.enableJavaScript);
    set("profile.default_content_setting_values.javascript", s.enableJavaScript ? 1 : 2);
    set("profile.default_content_setting_values.cookies", s.blockAllCookies ? 2 : 1);
    set("profile.cookie_controls_mode", s.preventCrossSiteTracking ? 1 : 0);
    set("webrtc.ip_handling_policy", s.hideIPAddressFromTrackers ? "default_public_interface_only" : "default");
}

void ContextPreferences::OnRequestContextInitialized(CefRefPtr<CefRequestContext> context) {
    if (!pending) return;
    applyPreferences(context, *pending, privateMode);
    pending.reset();
}

static void broadcastPrivacyConfigToClients(const sx::privacy::PolicySnapshot& snap, bool onlyPrivate = false) {
    std::vector<CefRefPtr<SafariumCefClient>> clients;
    {
        std::lock_guard lock(liveClientsMutex);
        clients.reserve(liveClients.size());
        for (auto* raw : liveClients) {
            if (!raw) continue;
            if (onlyPrivate && !raw->isPrivateClient()) continue;
            clients.emplace_back(raw);
        }
    }
    for (auto& c : clients) c->pushPrivacyConfig(snap);
}

void WebEngine::applySettings(const BrowserSettingsData& settings) {
    auto& cfg = engineConfig();
    {
        std::lock_guard lock(cfg.mu);
        cfg.settings = settings;
    }
    auto snap = sx::privacy::SXPrivacyEngine::Shared().UpdatePolicy(buildPolicySnapshot(settings));
    if (!initialized_) return;
    applyPreferences(CefRequestContext::GetGlobalContext(), settings, false);
    std::vector<CefRefPtr<CefRequestContext>> extraContexts;
    CefRefPtr<CefRequestContext> privCtx;
    {
        std::lock_guard lock(cfg.mu);
        privCtx = cfg.privateContext.readyForUpdate(settings);
        for (const auto& [pid, slot] : cfg.profileContexts) {
            if (auto ctx = slot.readyForUpdate(settings)) extraContexts.push_back(ctx);
        }
    }
    applyPreferences(privCtx, settings, true);
    for (const auto& ctx : extraContexts) applyPreferences(ctx, settings, false);
    if (snap) broadcastPrivacyConfigToClients(*snap, false);
}

void WebEngine::allowInsecureHTTPForHost(const std::string& host, bool isPrivate) {
    sx::privacy::SXPrivacyEngine::Shared().AllowInsecureHTTPForHost(host, isPrivate);
}

void WebEngine::resetPrivateSession() {
    auto& engine = sx::privacy::SXPrivacyEngine::Shared();
    engine.ResetIncognitoState();
    std::erase_if(sessionPermissions, [](const auto& kv) { return std::get<1>(kv.first); });
    if (!initialized_) return;
    auto& cfg = engineConfig();
    CefRefPtr<CefRequestContext> oldPrivate;
    {
        std::lock_guard lock(cfg.mu);
        oldPrivate.swap(cfg.privateContext.context);
        cfg.privateContext = {};
    }
    if (oldPrivate) {
        if (auto cm = oldPrivate->GetCookieManager(nullptr)) cm->DeleteCookies("", "", nullptr);
    }
    if (auto snap = engine.Snapshot()) broadcastPrivacyConfigToClients(*snap, true);
}

CefRefPtr<CefRequestContext> profileRequestContext(const std::string& id) {
    if (!WebEngine::shared().isAvailable()) return nullptr;
    if (id.empty() || id == "personal") return CefRequestContext::GetGlobalContext();
    auto& cfg = engineConfig();
    std::lock_guard lock(cfg.mu);
    if (cfg.retiredProfiles.contains(id)) return nullptr;
    auto& slot = cfg.profileContexts[id];
    if (slot.context) return slot.context;
    if (cfg.rootCachePath.empty()) return nullptr;
    // CEF requires an immediate child of its root for persistent storage.
    const auto path = cfg.rootCachePath / ProfileStore::cacheName(id);
    if (!site_storage::resume(path))
        std::fprintf(stderr, "[SafariumCPP] Profile site storage removal is pending. Restart to retry.\n");
    CefRequestContextSettings options;
    CefString(&options.cache_path) = path.native();
    slot.create(options, cfg.settings, false);
    return slot.context;
}

void WebEngine::clearProfileData(const std::string& profileId) {
    if (profileId.empty() || profileId == "personal") return;
    // A closing tab may still own the context. Reusing its path returns
    // that same live storage partition even after deleting files on disk.
    auto& cfg = engineConfig();
    std::lock_guard lock(cfg.mu);
    cfg.retiredProfiles.insert(profileId);
    cfg.profileContexts.erase(profileId);
}

void WebEngine::setDownloadsDirectory(const std::string& dir) {
    auto& cfg = engineConfig();
    std::lock_guard<std::mutex> lk(cfg.mu);
    cfg.downloadsDir = dir;
}

std::unique_ptr<WebTab> WebEngine::createTab(const std::string& initialUrl,
                                             int widthPt, int heightPt, float scaleFactor,
                                             WebTabCallbacks callbacks) {
    if (!initialized_) return mockFallback_ ? createMockBrowserTab(initialUrl,widthPt,heightPt,std::move(callbacks)) : nullptr;

    CefRefPtr<CefRequestContext> context;
    if (!callbacks.privateExtensionHostId.empty()) {
        if (initialUrl.rfind("chrome-extension://" + callbacks.privateExtensionHostId + "/", 0) != 0)
            return nullptr;
    } else if (callbacks.privateMode && !callbacks.extensionPopup) {
        auto& cfg = engineConfig();
        std::lock_guard lock(cfg.mu);
        if (!cfg.privateContext.context)
            cfg.privateContext.create(CefRequestContextSettings{}, cfg.settings, true);
        context = cfg.privateContext.context;
        if (!context) return nullptr;
    } else if (!callbacks.privateMode && !callbacks.extensionPopup &&
               !callbacks.profileId.empty() && callbacks.profileId != "personal") {
        context = profileRequestContext(callbacks.profileId);
        if (!context) return nullptr;
    }
    const uintptr_t hostWin = callbacks.displayWindow ? callbacks.displayWindow() : 0;
    const int displayHz = tabWindowRefreshRate(hostWin);
#if defined(__APPLE__)
    const bool useNativeChild = (hostWin != 0 || callbacks.preferNativeChild) &&
                                !callbacks.extensionPopup &&
                                !callbacks.backgroundCheck && !std::getenv("SAFARIUM_FORCE_OSR");
#endif
    CefRefPtr<CefDictionaryValue> extraInfo = CefDictionaryValue::Create();
#ifdef __APPLE__
    const bool useNativeTopInset = useNativeChild && macSupportsNativeTopContentInset();
    const int initTopInset = useNativeTopInset ? std::max(0, callbacks.initialTopInset) : 0;
    callbacks.initialTopInset = initTopInset;
    extraInfo->SetBool("sx_offscreen_shell", !useNativeChild);
    extraInfo->SetInt("sx_top_inset", 0);
    extraInfo->SetBool("sx_native_top_inset", useNativeTopInset);
    extraInfo->SetInt("sx_native_top_inset_px", initTopInset);
    extraInfo->SetBool("sx_glass_mode", callbacks.initialRefractiveGlass);
#endif
    extraInfo->SetBool("sx_defer_media", !callbacks.startActive);
    if (auto popup = callbacks.extensionPopup) {
        if (initialUrl.rfind("chrome-extension://" + popup->id + "/", 0) != 0) return nullptr;
        extraInfo->SetBool("sx_is_ext_popup", true);
        extraInfo->SetBool("sx_is_ext_popout", false);
        extraInfo->SetString("sx_ext_id", popup->id);
        extraInfo->SetString("sx_active_tab_url", popup->url);
        extraInfo->SetString("sx_active_tab_title", popup->title);
        extraInfo->SetInt("sx_active_tab_id", popup->tabID);
        extraInfo->SetBool("sx_active_tab_incognito", callbacks.privateMode);
        extraInfo->SetBool("sx_active_tab_loading", popup->loading);
        extraInfo->SetInt("sx_host_win_width", popup->width);
        extraInfo->SetInt("sx_host_win_height", popup->height);
    } else if (auto snap = sx::privacy::SXPrivacyEngine::Shared().Snapshot()) {
        populatePrivacyExtraInfo(extraInfo, *snap, callbacks.privateMode);
    }
    CefRefPtr<SafariumCefClient> client =
        new SafariumCefClient(widthPt, heightPt, scaleFactor, std::move(callbacks), initialUrl);

    CefWindowInfo windowInfo;
#if defined(__APPLE__)
    if (useNativeChild) {
        const int initW = std::max(1, widthPt);
        const int initH = std::max(1, heightPt) + initTopInset;
        uintptr_t container = createMacNativeTabContainer(initW, initH);
        setMacNativeTabTopInset(container, initTopInset);
        attachMacNativeTabContainerForInit(container, hostWin, initW, initH);
        client->setNativeContainer(container);
        windowInfo.SetAsChild(static_cast<CefWindowHandle>(macNativeTabContainerNSView(container)),
                              CefRect(0, 0, initW, initH));
    } else {
        windowInfo.SetAsWindowless(kNullWindowHandle);
        windowInfo.shared_texture_enabled = useMacAcceleratedPaint();
    }
#else
    windowInfo.SetAsWindowless(kNullWindowHandle);
#endif

    CefBrowserSettings browserSettings;
    // CEF requires an integer frame budget. Retry failed display queries
    // after creation, keeping the last known good rate on subsequent failures.
    browserSettings.windowless_frame_rate = displayHz > 0 ? displayHz : 60;
    {
        auto& cfg = engineConfig();
        std::lock_guard lock(cfg.mu);
        if (cfg.settings.minFontEnabled)
            browserSettings.minimum_font_size = BrowserSettingsData::fontSizes[cfg.settings.minFontSize];
    }
    browserSettings.background_color = CefColorSetARGB(255, 255, 255, 255);

    if (!CefBrowserHost::CreateBrowser(windowInfo, client, initialUrl, browserSettings, extraInfo, context)) return nullptr;
    return std::make_unique<CefWebTab>(std::move(client));
}

} // namespace safarium
