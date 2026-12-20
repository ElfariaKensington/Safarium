#pragma once
#include "web_engine.hpp"
namespace safarium {
std::unique_ptr<WebTab> createMockBrowserTab(std::string url,int width,int height,WebTabCallbacks callbacks);
}
