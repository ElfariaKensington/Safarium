#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace safarium {

// Asynchronous, browser-process UI-thread service. Cancel before CEF shutdown.
// PNG is either a high-resolution touch icon or a small candidate for color analysis.
// An unavailable icon is represented by an empty vector.
class TouchFetcher {
public:
    using Callback = std::function<void(std::vector<uint8_t>, std::string)>;
    using DescriptionCallback = std::function<void(std::string)>;
    using PreviewCallback = std::function<void(std::vector<uint8_t>, std::string)>;
    TouchFetcher();
    ~TouchFetcher();
    TouchFetcher(const TouchFetcher&) = delete;
    TouchFetcher& operator=(const TouchFetcher&) = delete;
    void request(std::string pageURL, Callback callback, bool favicon = false);
    void requestDescription(std::string pageURL, DescriptionCallback callback);
    void requestPagePreview(std::string pageURL, PreviewCallback callback);
    void cancelAll();

private:
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace safarium
