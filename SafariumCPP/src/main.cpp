#include "fullscreen_controller.hpp"
#include "safarium_app.hpp"
#include "web_engine.hpp"

#ifdef __APPLE__
extern "C" void SafariumStartFirstLaunchPermissions();
#endif

#ifdef _WIN32
#include "include/cef_sandbox_win.h"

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

    safarium::SafariumApp app;
    if (!engine.initialize(argc, argv, sandbox, &app.privacyEngine(),
                           app.settingsStore().data().downloadsLocation)) {
        engine.enableMockFallback();
    }
#ifdef __APPLE__
    safarium::installBrowserFullscreenToolbarHandling();
    SafariumStartFirstLaunchPermissions();
#endif
    app.openInitialTabs(true);
    const int status = lg::runPlatformApp(app, app.configureNativeApplication());
    lg::clearApplicationMenuBar();
    lg::setNotificationActivationCallback({});
    app.closeWebTabs();
    engine.shutdown();
    return status;
}
