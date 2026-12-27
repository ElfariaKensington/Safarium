#include "../resources/fonts/ui_fonts.hpp"
#include "fullscreen_controller.hpp"
#include "safarium_app.hpp"
#include "web_engine.hpp"
#include <cstdio>

#ifdef __APPLE__
#include "external_open_mac.hpp"
#include <dispatch/dispatch.h>
#include <signal.h>
#endif

#ifdef _WIN32
#include "include/cef_sandbox_win.h"
#include <ole2.h>

extern "C" __declspec(dllexport) int RunWinMain(HINSTANCE instance, LPWSTR, int,
                                               void* sandbox, cef_version_info_t*) {
    if (!sandbox) return 1;
    int argc = 0;
    char** argv = nullptr;
#else
int main(int argc, char** argv) {
    void* sandbox = nullptr;
#endif
    auto& engine = safarium::WebEngine::shared();
    const int result = engine.executeSubprocess(argc, argv, sandbox);
    if (result >= 0) return result;
    safarium::configureUI();

#ifdef _WIN32
    // The windowed browser/UI thread owns native OLE drag sessions.
    const HRESULT oleStatus = OleInitialize(nullptr);
    struct OleLifetime { bool initialized; ~OleLifetime() { if (initialized) OleUninitialize(); } } ole{SUCCEEDED(oleStatus)};
    if (FAILED(oleStatus)) std::fprintf(stderr, "[SafariumCPP] OLE initialization failed: 0x%08lx\n", static_cast<unsigned long>(oleStatus));
#endif
    const bool firstLaunch = safarium::BrowserSettingsStore::isNewInstallation();
    safarium::SafariumApp app;
    if (!engine.initialize(argc, argv, sandbox, &app.privacyEngine(),
                           app.settingsStore().data().downloadsLocation)) {
        engine.enableMockFallback();
    } else if (!app.browserProfile()->profiles.finishPendingDeletions()) {
        std::fprintf(stderr, "[SafariumCPP] Could not finish removing a deleted profile. Will retry on restart.\n");
    }
#ifdef __APPLE__
    safarium::installBrowserFullscreenToolbarHandling();
#endif
    app.beginWelcome(firstLaunch);
    auto lifecycle = app.configureNativeApplication();
    app.openInitialTabs(true);
#ifdef __APPLE__
    // Run normal quit callbacks on the main queue, never in a signal handler.
    auto terminate = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
    struct sigaction previous{}, action{};
    action.sa_handler = [](int) {};
    sigemptyset(&action.sa_mask);
    if (terminate) {
        dispatch_source_set_event_handler_f(terminate, [](void*) { lg::requestApplicationQuit(); });
        dispatch_resume(terminate);
        sigaction(SIGTERM, &action, &previous);
    }
    safarium::installExternalOpenHandler([&app](const auto& urls) { app.openExternalURLs(urls); }, argc, argv);
#endif
    const int status = lg::runPlatformApp(app, std::move(lifecycle));
#ifdef __APPLE__
    if (terminate) {
        sigaction(SIGTERM, &previous, nullptr);
        dispatch_source_cancel(terminate);
        dispatch_release(terminate);
    }
    safarium::removeExternalOpenHandler();
#endif
    lg::clearApplicationMenuBar();
    lg::setNotificationActivationCallback({});
    app.closeWebTabs();
    engine.shutdown();
    return status;
}
