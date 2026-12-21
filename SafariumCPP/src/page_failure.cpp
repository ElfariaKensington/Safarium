#include "page_failure.hpp"
#include <algorithm>
#include <sstream>

namespace safarium {
using namespace lg;

namespace {

std::string displayURL(const std::string& url) {
    const auto first = url.find_first_not_of('/');
    if (first == std::string::npos) return {};
    return url.substr(first, url.find_last_not_of('/') - first + 1);
}

std::string detailText(const WebPageLoadError& error, const std::string& app) {
    const auto url = displayURL(error.failedUrl);
    auto host = BrowserSettingsStore::extractHost(error.failedUrl);
    if (host.empty()) host = url;
    const std::string prefix = app + " can’t open the page “" + url + "” because ";
    const std::string dropped = "the server unexpectedly dropped the connection. This sometimes occurs when the server is busy. Wait for a few minutes, and then try again.";
    switch (error.errorCode) {
    case PageFailureState::kRepeatedRendererCrash:
        return "A problem repeatedly occurred on “" + url + "”. " + app + " reloaded the webpage, but it stopped working again. Reload the page to try again.";
    case -20: case -27: case -30:
        if (error.failedUrl.starts_with("chrome-extension:"))
            return app + " can’t open this extension page because access to it was blocked.";
        return prefix + "access to this page was blocked.";
    case -105: case -137:
        return prefix + app + " can’t find the server “" + host + "”.";
    case -106:
        return prefix + "your computer is not connected to the Internet.";
    case -102:
        return prefix + app + " can’t connect to the server “" + host + "”.";
    case -118: case -7:
        return prefix + "the server where this page is located isn’t responding.";
    case -100: case -101: case -103: case -104: case -324:
        return prefix + dropped;
    case -310:
        return prefix + "too many redirects occurred trying to open “" + url + "”.";
    case -300: case -301: case -302:
        return app + " can’t open “" + url + "” because Internet addresses starting with “" +
               error.failedUrl.substr(0, error.failedUrl.find(':')) + "” are not recognized.";
    default:
        if ((error.errorCode >= -217 && error.errorCode <= -200) ||
            error.errorCode == -107 || error.errorCode == -113 || error.errorCode == -117)
            return prefix + app + " can’t establish a secure connection to the server “" + host + "”.";
        const auto first = error.errorText.find_first_not_of(" \r\n\t");
        if (first == std::string::npos) return prefix + dropped;
        return prefix + "an error occurred (" + error.errorText.substr(first, error.errorText.find_last_not_of(" \r\n\t") - first + 1) + ").";
    }
}

// Wrapping is limited to the source view's two heading and six detail lines.
std::vector<std::string> wrap(Renderer& renderer, const std::string& text, float width,
                              float size, FontWeight weight, size_t limit) {
    std::vector<std::string> lines;
    std::string line, word;
    std::istringstream words(text);
    while (words >> word) {
        std::string next = line.empty() ? word : line + " " + word;
        if (!line.empty() && renderer.measureTextWidth(next, size, weight) > width) {
            lines.push_back(std::move(line));
            if (lines.size() == limit) break;
            line.clear();
        }
        if (!line.empty()) line += ' ';
        line += word;
        while (renderer.measureTextWidth(line, size, weight) > width && lines.size() < limit) {
            size_t end = 0;
            size_t lastFit = 0;
            do {
                ++end;
                while (end < line.size() && (static_cast<unsigned char>(line[end]) & 0xc0) == 0x80) ++end;
                if (renderer.measureTextWidth(line.substr(0, end), size, weight) > width) break;
                lastFit = end;
            } while (end < line.size());
            const size_t cut = lastFit ? lastFit : end;
            lines.push_back(line.substr(0, cut));
            line.erase(0, cut);
        }
        if (lines.size() == limit) break;
    }
    if (!line.empty() && lines.size() < limit) lines.push_back(std::move(line));
    return lines;
}

Rect dismissRect(Rect b) { return {b.x + 12, b.y + (b.h - 16) / 2, 16, 16}; }
Rect reloadRect(Rect b) { return {b.right() - 76, b.y + (b.h - 22) / 2, 64, 22}; }

} // namespace

void PageFailureState::fail(const WebPageLoadError& error) {
    if (error.errorCode == -3) return; // ERR_ABORTED: intentional cancel or a superseded navigation.
    error_ = error;
    retrying_ = false;
    recovery_.reset();
    if (banner_ == Banner::Unresponsive) dismissBanner();
}

void PageFailureState::clearError() {
    error_.reset();
    retrying_ = false;
    recovery_.reset();
}

void PageFailureState::finishRetry() {
    if (retrying_) clearError();
}

void PageFailureState::rendererTerminated(WebRenderTermination reason, const std::string& url) {
    if (banner_ == Banner::Unresponsive) dismissBanner();
    if (reason != WebRenderTermination::EvictedForMemory && lastRecovery_ &&
        Clock::now() - *lastRecovery_ < std::chrono::seconds(30)) {
        lastRecovery_.reset();
        fail({url.empty() ? "about:blank" : url, kRepeatedRendererCrash, {}});
        return;
    }
    if (!error_) recovery_ = reason;
}

bool PageFailureState::takeRecovery() {
    if (!recovery_ || error_) return false;
    if (*recovery_ != WebRenderTermination::EvictedForMemory) {
        lastRecovery_ = Clock::now();
        bannerShownAt_ = *lastRecovery_;
        banner_ = Banner::CrashReload;
    }
    recovery_.reset();
    return true;
}

void PageFailureState::setResponsive(bool responsive) {
    if (!responsive && !error_ && banner_ != Banner::Unresponsive) {
        bannerShownAt_ = Clock::now();
        banner_ = Banner::Unresponsive;
        pressed_ = Button::None;
    } else if (responsive && banner_ == Banner::Unresponsive) {
        dismissBanner();
    }
}

void PageFailureState::dismissBanner() {
    banner_ = Banner::None;
    pressed_ = Button::None;
}

PageFailureState::Banner PageFailureState::visibleBanner() const {
    if (banner_ == Banner::CrashReload && Clock::now() - bannerShownAt_ >= std::chrono::seconds(8)) return Banner::None;
    return banner_;
}

float PageFailureState::bannerHeight() const {
    return visibleBanner() == Banner::None ? 0 : kBannerHeight;
}

void PageFailureState::drawError(const ElementContext& ctx, DrawList& out, Renderer& renderer,
                                 Rect bounds, const std::string& appName) const {
    if (!error_ || bounds.w <= 0 || bounds.h <= 0) return;
    out.uiMainRects.push_back(makeRectCmd(ctx, bounds, 0, Vec4::hex(0xf6f6f6)));
    const auto ink = Vec4::hex(0x7e7e7f);
    const Vec4 clip{bounds.x, bounds.y, bounds.w, bounds.h};
    const std::string heading = error_->errorCode == kRepeatedRendererCrash
        ? "A problem repeatedly occurred" : appName + " Can’t Open the Page";
    auto headline = wrap(renderer, heading, std::max(1.f, std::min(500.f, bounds.w - 80)), 26, FontWeight::Bold, 2);
    auto detail = wrap(renderer, detailText(*error_, appName), std::max(1.f, std::min(480.f, bounds.w - 80)), 13.5f, FontWeight::Regular, 6);
    float height = headline.size() * 31.f + 12 + detail.size() * 19.f;
    float y = bounds.center().y - height / 2 - 12;
    for (const auto& line : headline) {
        putTextCmd(ctx, out, line, bounds.center().x, y + 15.5f, 26, FontWeight::Bold, ink, 1, 1, clip);
        y += 31;
    }
    y += 12;
    for (const auto& line : detail) {
        putTextCmd(ctx, out, line, bounds.center().x, y + 9.5f, 13.5f, FontWeight::Regular, ink, 1, 1, clip);
        y += 19;
    }
}

void PageFailureState::drawBanner(const ElementContext& ctx, DrawList& out, Renderer&, Rect bounds) const {
    const auto kind = visibleBanner();
    if (kind == Banner::None || bounds.w <= 0) return;
    bounds.h = kBannerHeight;
    const float age = std::chrono::duration<float>(Clock::now() - bannerShownAt_).count();
    const ScopedPopoverTransform fade(out, {{}, 1.f, std::min(1.f, age / .16f)});
    const auto bg = ctx.darkMode ? Vec4::hex(0x29292c) : Vec4::hex(0xffffff);
    const auto ink = ctx.darkMode ? Vec4::hex(0xf2f2f2) : Vec4::hex(0x212121);
    const auto dim = ctx.darkMode ? Vec4::rgba(1, 1, 1, .38f) : Vec4::hex(0x9e9e9e);
    out.uiMainRects.push_back(makeRectCmd(ctx, bounds, 0, bg));
    out.uiMainRects.push_back(makeRectCmd(ctx, {bounds.x, bounds.bottom() - .5f, bounds.w, .5f}, 0,
                                        ctx.darkMode ? Vec4::rgba(1,1,1,.10f) : Vec4::rgba(0,0,0,.08f)));
    auto close = dismissRect(bounds);
    putTextCmd(ctx, out, "sf:xmark.circle.fill", close.center().x, close.center().y, 13.5f, FontWeight::Regular, dim, 1, 1);
    auto reload = reloadRect(bounds);
    const float right = kind == Banner::Unresponsive ? reload.x - 10 : bounds.right() - 12;
    const auto label = kind == Banner::Unresponsive ? "This webpage is not responding." : "This webpage was reloaded because a problem occurred.";
    const Rect labelClip{close.right() + 8, bounds.y, std::max(0.f, right - (close.right() + 8)), bounds.h};
    putTextCmd(ctx, out, label, labelClip.x, bounds.center().y, 12.5f, FontWeight::Regular, ink, 0, 1,
               {labelClip.x, labelClip.y, labelClip.w, labelClip.h});
    if (kind == Banner::Unresponsive) {
        const auto fill = ctx.darkMode ? Vec4::hex(pressed_ == Button::Reload ? 0x4b4b50 : 0x3a3a3f) : Vec4::hex(pressed_ == Button::Reload ? 0xe5e5e5 : 0xf6f6f6);
        out.uiMainRects.push_back(makeRectCmd(ctx, reload, 5, fill, dim, .5f));
        putTextCmd(ctx, out, "Reload", reload.center().x, reload.center().y, 12, FontWeight::Regular, ink, 1, 1);
    }
}

PageBannerAction PageFailureState::bannerInput(const InputEvent& e, Rect bounds) {
    auto kind = visibleBanner();
    if (kind == Banner::None) return PageBannerAction::None;
    bounds.h = kBannerHeight;
    const Vec2 pt{e.x, e.y};
    if (e.type == InputEvent::Cancel || e.type == InputEvent::FocusLost) {
        pressed_ = Button::None;
        return PageBannerAction::None;
    }
    const auto hit = dismissRect(bounds).contains(pt) ? Button::Dismiss :
        kind == Banner::Unresponsive && reloadRect(bounds).contains(pt) ? Button::Reload : Button::None;
    if (e.type == InputEvent::MouseDown && bounds.contains(pt)) {
        pressed_ = hit;
        return PageBannerAction::Consumed;
    }
    if (e.type == InputEvent::MouseUp && pressed_ != Button::None) {
        const auto action = pressed_ == hit ? hit : Button::None;
        pressed_ = Button::None;
        if (action != Button::None) dismissBanner();
        return action == Button::Reload ? PageBannerAction::Reload : PageBannerAction::Consumed;
    }
    return bounds.contains(pt) && e.type != InputEvent::KeyDown ? PageBannerAction::Consumed : PageBannerAction::None;
}

} // namespace safarium
