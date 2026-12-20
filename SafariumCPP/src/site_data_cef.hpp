#pragma once
#include "website_data.hpp"

namespace safarium {
void configureWebsiteData(WebsiteDataSheet& sheet);
void clearWebsiteData(std::function<void(bool)> complete);
}
