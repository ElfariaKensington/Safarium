#pragma once
#include "website_data.hpp"

namespace safarium {
void configureWebsiteData(WebsiteDataSheet& sheet, const std::string& profileId);
void clearWebsiteData(const std::string& profileId, std::function<void(bool)> complete);
}
