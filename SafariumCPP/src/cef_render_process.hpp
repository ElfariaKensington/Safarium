#pragma once

#include "include/cef_app.h"
#include "include/cef_command_line.h"

namespace safarium {

void initRenderPrivacyFromCommandLine(CefRefPtr<CefCommandLine> commandLine);
CefRefPtr<CefApp> makeCefRenderApp();

} // namespace safarium
