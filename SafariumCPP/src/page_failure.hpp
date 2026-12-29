#pragma once
#include "glass_button_style.hpp"

#include "context_menu.hpp"
#include "web_engine.hpp"
#include <chrono>
#include <optional>

namespace safarium {

enum class PageBannerAction { None, Consumed, Reload };

class PageFailureState {
public:
    static constexpr float kBannerHeight = 36;
    static constexpr int kRepeatedRendererCrash = 990001;
    static lg::Vec4 background() { return lg::Vec4::hex(0xf6f6f6); }

    const std::optional<WebPageLoadError>& error() const { return error_; }
    void fail(const WebPageLoadError& error);
    void clearError();
    bool retrying() const { return retrying_; }
    void beginRetry() { retrying_ = error_.has_value(); }
    void cancelRetry() { retrying_ = false; }
    void finishRetry();
    void rendererTerminated(WebRenderTermination reason, const std::string& url);
    bool takeRecovery();
    void setResponsive(bool responsive);
    void dismissBanner();
    float bannerHeight() const;

    void drawError(const lg::ElementContext&, lg::DrawList&, lg::Renderer&,
                   lg::Rect bounds, const std::string& appName = "Safarium", float offset = 0) const;
    void drawBanner(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, lg::Rect bounds);
    PageBannerAction bannerInput(const lg::InputEvent&, lg::Rect bounds);

private:
    GlassPress glassPress_;
    using Clock = std::chrono::steady_clock;
    enum class Banner { None, CrashReload, Unresponsive };
    enum class Button { None, Dismiss, Reload };
    std::optional<WebPageLoadError> error_;
    std::optional<WebRenderTermination> recovery_;
    std::optional<Clock::time_point> lastRecovery_;
    Clock::time_point bannerShownAt_{};
    Banner banner_ = Banner::None;
    Button pressed_ = Button::None;
    bool retrying_ = false;

    Banner visibleBanner() const;
};

} // namespace safarium
