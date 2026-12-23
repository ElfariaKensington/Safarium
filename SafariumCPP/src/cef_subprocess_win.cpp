#include "cef_render_process.hpp"
#include "include/cef_sandbox_win.h"
#include "include/cef_command_line.h"

extern "C" CEF_BOOTSTRAP_EXPORT int RunWinMain(HINSTANCE instance, LPWSTR, int,
                                               void* sandbox, cef_version_info_t*) {
    if (!sandbox) return 1;
    auto command = CefCommandLine::CreateCommandLine();
    command->InitFromString(GetCommandLineW());
    if (command->GetSwitchValue("type").empty()) return 1;
    safarium::initRenderPrivacyFromCommandLine(command);
    CefMainArgs args(instance);
    auto app = safarium::makeCefRenderApp();
    return CefExecuteProcess(args, app, sandbox);
}
