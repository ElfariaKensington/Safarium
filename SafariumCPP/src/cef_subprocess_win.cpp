#include "cef_render_process.hpp"
#include "include/cef_sandbox_win.h"

extern "C" CEF_BOOTSTRAP_EXPORT int RunWinMain(HINSTANCE instance, LPWSTR, int,
                                               void* sandbox, cef_version_info_t*) {
    if (!sandbox) return 1;
    CefMainArgs args(instance);
    auto app = safarium::makeCefRenderApp();
    return CefExecuteProcess(args, app, sandbox);
}
