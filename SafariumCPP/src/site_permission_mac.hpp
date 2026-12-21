#pragma once
#include <cstdint>
#include <functional>
#include <string>

namespace safarium {
std::function<void()> showSitePermissionSheet(intptr_t number, const std::string& question,
                                              const std::string& detail, std::function<void(bool)> reply);
}
