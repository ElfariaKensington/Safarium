#pragma once
#include "site_permission.hpp"
#include <cstdint>

namespace safarium {
#ifdef __APPLE__
std::function<void()> showBrowserAlert(intptr_t window, const lg::AlertOptions&, lg::AlertCompletion);
#endif

// Keep the result and lifetime tied to the presenting window, including when
// AppKit is waiting for a previous sheet to finish closing.
class BrowserAlert {
    lg::AlertOptions options_;
    lg::AlertCompletion reply_;
    std::function<void()> cancel_;
    SitePermissionDialog portable_;
    bool pending_ = false;

    void finish(lg::AlertResult result) {
        pending_ = false;
        cancel_ = {};
        options_ = {};
        if (auto done = std::exchange(reply_, {})) done(std::move(result));
    }

public:
    std::function<lg::Image()> icon;
    std::function<std::optional<intptr_t>()> nativeWindow;
    ~BrowserAlert() { if (cancel_) cancel_(); }
    bool isOpen() const { return bool(reply_); }
    bool isRendered() const { return portable_.isRendered(); }
    bool isAnimating() const { return portable_.isAnimating(); }
    std::string promptText() const {
        if (isRendered()) return portable_.promptText();
        return options_.prompt ? options_.prompt->initialText : std::string{};
    }
    void dismiss() {
        if (!isOpen()) return;
        if (auto cancel = std::exchange(cancel_, {})) cancel();
        portable_.dismiss();
        finish({});
    }
    bool present(lg::AlertOptions options, lg::AlertCompletion reply) {
        if (isOpen() || !reply || options.actions.empty()) return false;
        options_ = std::move(options);
        reply_ = std::move(reply);
        pending_ = true;
        tryPresent();
        return true;
    }
    void tryPresent() {
        if (!pending_) return;
#ifdef __APPLE__
        if (nativeWindow) {
            if (auto window = nativeWindow()) {
                if (!*window) return;
                cancel_ = showBrowserAlert(*window, options_, [this](lg::AlertResult r) { finish(std::move(r)); });
                pending_ = !cancel_;
                return;
            }
        }
#endif
        pending_ = false;
        auto image = options_.iconImage;
        if (!image && icon) image = icon();
        portable_.presentAlert(std::move(image), options_, [this](lg::AlertResult r) { finish(std::move(r)); });
    }
    void input(const lg::InputEvent& event, float time) { portable_.input(event, time); }
    void draw(const lg::ElementContext& ctx, lg::DrawList& out, lg::Renderer& renderer) {
        portable_.draw(ctx, out, renderer);
    }
};
}
