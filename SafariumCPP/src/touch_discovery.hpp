#pragma once

#include <string>
#include <vector>

namespace safarium {

struct TouchCandidate {
    std::string url;
    bool strictSquare = false;
};

struct TouchDiscovery {
    std::vector<TouchCandidate> probes;
    std::string manifestURL;
    std::string themeColorHex;
    std::string description;
};

// requestedURL allows root probes on the original origin after a redirect.
TouchDiscovery discoverTouchIcons(const std::string& html, const std::string& finalURL,
                                 const std::string& requestedURL = {});
std::string discoverPageDescription(const std::string& html);
std::vector<TouchCandidate> discoverPagePreviewImages(const std::string& html, const std::string& finalURL);
std::vector<TouchCandidate> discoverTabFavicons(const std::string& html, const std::string& finalURL,
                                               const std::string& rootURL, bool* hasDeclared = nullptr);
std::vector<TouchCandidate> manifestTouchIcons(const std::string& json, const std::string& manifestURL);

} // namespace safarium
