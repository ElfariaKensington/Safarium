#pragma once

#include "include/cef_request_context.h"
#include <string>

namespace safarium {
// Shared by page creation and site-data operations on the CEF UI thread.
CefRefPtr<CefRequestContext> profileRequestContext(const std::string& id);
}
