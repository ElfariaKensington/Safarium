#pragma once

#include <functional>
#include <string>
#include <vector>

namespace safarium {
using ExternalOpenHandler = std::function<void(const std::vector<std::string>&)>;
void installExternalOpenHandler(ExternalOpenHandler handler, int argc, char** argv);
void removeExternalOpenHandler();
bool openExternalArguments(const std::vector<std::string>& args);
bool isDefaultBrowser();
void requestDefaultBrowser(std::function<void(std::string)> completion);
std::string browserDocumentURL(const std::string& url);
} // namespace safarium
