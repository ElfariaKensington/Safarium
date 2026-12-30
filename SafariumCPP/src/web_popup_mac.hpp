#pragma once
#include "include/cef_client.h"
#include <atomic>
#include <memory>
#include <vector>

namespace safarium {
using WebPopups = std::vector<CefRefPtr<CefBrowser>>;
CefRefPtr<CefClient> createWebPopup(CefWindowInfo& info, const CefPopupFeatures& features,
                                    const std::shared_ptr<WebPopups>& owner, std::atomic<int>& outstanding);
}
