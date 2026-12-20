#include "video_overlay.hpp"
#include "json_lite.hpp"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string_view>

namespace safarium {
using namespace lg;
namespace {
Rect intersection(Rect a, Rect b) {
    const float left = std::max(a.x, b.x), top = std::max(a.y, b.y);
    return {left, top, std::max(0.f, std::min(a.right(), b.right()) - left),
                      std::max(0.f, std::min(a.bottom(), b.bottom()) - top)};
}
bool usable(Rect r) { return r.w > 0 && r.h > 0 && std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.right()) && std::isfinite(r.bottom()); }
Vec4 clip(Rect r) { return {r.x, r.y, r.w, r.h}; }
Rect centered(float x, float y, float side) { return {x - side * .5f, y - side * .5f, side, side}; }
}

std::optional<VideoState> VideoState::parse(const std::string& text) {
    Json json;
    if (!Json::parse(text, json) || !json.isObject()) return {};
    VideoState state;
    state.currentTime = json.get("cur").asDouble();
    state.duration = json.get("dur").asDouble();
    state.paused = json.get("paused").asBool(true);
    state.muted = json.get("muted").asBool(false);
    state.volume = json.get("vol").asDouble(1);
    state.cornerRadius = float(json.get("radius").asDouble());
    state.clipTop = float(json.get("clipTop").asDouble());
    state.clipBottom = float(json.get("clipBottom").asDouble());
    return state;
}
std::string formatVideoTime(double sec) {
    if (!std::isfinite(sec) || sec < 0 || sec >= double(std::numeric_limits<int64_t>::max())) return "0:00";
    const auto seconds = static_cast<int64_t>(sec);
    const auto h = seconds / 3600, m = (seconds % 3600) / 60, s = seconds % 60;
    std::ostringstream label;
    if (h > 0) label << h << ':' << std::setw(2) << std::setfill('0') << m;
    else label << m;
    label << ':' << std::setw(2) << std::setfill('0') << s;
    return label.str();
}

VideoHudLayout VideoHudLayout::compute(Rect r, bool resting) {
    VideoHudLayout result;
    if (!usable(r)) return result;
    const float dim = std::min(r.w, r.h);
    const float pad = std::round(std::clamp(dim * .05f, 8.f, 18.f));
    const float sm = std::round(std::clamp(dim * .145f, 24.f, 38.f));
    const float md = std::round(std::clamp(dim * .20f, 32.f, 52.f));
    const float lg = std::round(std::clamp(dim * .27f, 44.f, 68.f));
    const float gap = std::round(std::clamp(r.w * .065f, 12.f, 32.f));
    const float pillH = std::round(std::clamp(dim * .14f, 24.f, 38.f));
    result.hide = {r.x + pad, r.y + pad, sm, sm};
    result.pip = {r.right() - pad - sm, r.y + pad, sm, sm};
    result.showFullscreen = r.w >= 420 && r.h >= 240;
    result.fullscreen = {result.pip.x - sm - 8, result.pip.y, sm, sm};
    const float pillW = std::min(640.f, std::max(80.f, r.w - pad * 2));
    result.pill = {r.center().x - pillW / 2, r.bottom() - pad - pillH, pillW, pillH};
    const float centerY = r.y + (resting ? r.h * .5f : (r.h - pillH * .55f) * .5f);
    result.play = centered(r.center().x, centerY, lg);
    result.back10 = {result.play.x - gap - md, centerY - md / 2, md, md};
    result.forward10 = {result.play.right() + gap, centerY - md / 2, md, md};
    const float volSize = std::max(20.f, pillH - 4);
    result.volumeButton = {result.pill.right() - volSize - 4, result.pill.center().y - volSize / 2, volSize, volSize};
    const float scrubH = std::clamp(std::round(pillH * .34f), 7.f, 11.f);
    const float scrubY = result.pill.center().y - scrubH / 2;
    result.showTimes = r.w >= 460;
    if (result.showTimes) {
        result.currentLabel = {result.pill.x + 12, result.pill.center().y - 7, 38, 14};
        result.durationLabel = {result.volumeButton.x - 44, result.pill.center().y - 7, 38, 14};
        const float sx = result.currentLabel.right() + 8;
        result.scrubTrack = {sx, scrubY, std::max(24.f, result.durationLabel.x - sx - 8), scrubH};
    } else {
        const float sx = result.pill.x + 12;
        result.scrubTrack = {sx, scrubY, std::max(24.f, result.volumeButton.x - sx - 8), scrubH};
    }
    const float popH = std::min(104.f, std::max(64.f, r.h - pillH - pad * 2.5f));
    const float popX = r.x + std::max(4.f, std::min(r.w - 38, result.volumeButton.center().x - r.x - 17));
    result.volumePopover = {popX, result.pill.y - popH - 8, 34, popH};
    result.volumeTrack = {result.volumePopover.center().x - 3, result.volumePopover.y + 12, 6, std::max(20.f, popH - 24)};
    return result;
}

void VideoOverlay::Tween::set(float destination, float seconds, bool reduced) {
    if (target == destination && !reduced) return;
    start = value;
    target = destination;
    elapsed = 0;
    duration = reduced ? 0.f : seconds;
    if (duration <= 0) value = target;
}
void VideoOverlay::Tween::step(float dt) {
    if (value == target) return;
    elapsed = std::min(duration, elapsed + dt);
    const float t = duration > 0 ? elapsed / duration : 1;
    value = lerpf(start, target, t * t * (3 - 2 * t));
}
bool VideoOverlay::Hud::resting() const {
    return state.paused && !hoveringHUD && !hoveringControl && !scrubbing && !draggingVolume;
}
VideoOverlay::Hud* VideoOverlay::find(const std::string& tab, const std::string& video) {
    auto it = std::find_if(huds_.begin(), huds_.end(), [&](auto& hud) { return hud.tab == tab && hud.video == video; });
    return it == huds_.end() ? nullptr : &*it;
}
const VideoOverlay::Hud* VideoOverlay::find(const std::string& tab, const std::string& video) const {
    auto it = std::find_if(huds_.begin(), huds_.end(), [&](const auto& hud) { return hud.tab == tab && hud.video == video; });
    return it == huds_.end() ? nullptr : &*it;
}
bool VideoOverlay::visible(const Hud& hud) const { return hud.visible && hud.tab == activeTab_; }
size_t VideoOverlay::visibleCount() const {
    return std::count_if(huds_.begin(), huds_.end(), [&](const auto& hud) { return visible(hud); });
}
std::optional<Rect> VideoOverlay::videoFrame(const std::string& tab, const std::string& video) const {
    if (auto* hud = find(tab, video)) return hud->frame;
    return {};
}
bool VideoOverlay::videoVisible(const std::string& tab, const std::string& video) const {
    const auto* hud = find(tab, video);
    return hud && visible(*hud);
}
Rect VideoOverlay::visibleRect(const Hud& hud) const {
    const float top = std::max(0.f, hud.state.clipTop), bottom = std::max(0.f, hud.state.clipBottom);
    Rect region{hud.frame.x, hud.frame.y + top, hud.frame.w, std::max(0.f, hud.frame.h - top - bottom)};
    return usable(viewport_) ? intersection(region, viewport_) : region;
}

void VideoOverlay::setActiveTab(std::string tab) {
    if (activeTab_ == tab) return;
    resetCapture();
    for (auto& hud : huds_) if (visible(hud)) updateHover(hud, false, {}, false);
    activeTab_ = std::move(tab);
}
void VideoOverlay::clearTab(const std::string& tab) {
    if (capture_ && capture_->tab == tab) capture_.reset();
    std::erase_if(huds_, [&](const auto& hud) { return hud.tab == tab; });
}
void VideoOverlay::clear() { capture_.reset(); huds_.clear(); activeTab_.clear(); }

void VideoOverlay::updateVideo(const std::string& tab, const std::string& video, const std::string& json, Rect rect, bool shown) {
    if (video.empty()) return;
    auto* hud = find(tab, video);
    if (!shown || json.empty()) {
        if (!hud) return;
        if (capture_ && capture_->tab == tab && capture_->video == video) resetCapture();
        hud->visible = false;
        updateHover(*hud, false, {}, false);
        if (json.empty()) std::erase_if(huds_, [&](const auto& current) { return current.tab == tab && current.video == video; });
        return;
    }
    if (!hud) {
        huds_.emplace_back();
        hud = &huds_.back();
        hud->tab = tab; hud->video = video;
    }
    const bool wasPlaying = !hud->state.paused;
    hud->visible = true;
    hud->frame = rect;
    hud->state = VideoState::parse(json).value_or(VideoState{});
    if (!hud->scrubbing) {
        const auto d = hud->state.duration;
        hud->progress = d > 0 && std::isfinite(d) && std::isfinite(hud->state.currentTime)
            ? std::clamp(hud->state.currentTime / d, 0., 1.) : 0;
    }
    if (!hud->draggingVolume) hud->volume = hud->state.muted ? 0 : std::clamp(hud->state.volume, 0., 1.);
    if (!hud->state.paused && !wasPlaying) {
        hud->manualHidden = false;
        scheduleAutoHide(*hud, 1.8);
    } else if (hud->state.paused && wasPlaying) {
        hud->autoHideAt.reset();
        if (!hud->manualHidden) showChrome(*hud, true);
    }
    updateResting(*hud);
}

VideoOverlay::Hud* VideoOverlay::underPointer(Vec2 point) {
    for (auto i = huds_.rbegin(); i != huds_.rend(); ++i) {
        if (!visible(*i)) continue;
        const auto rect = visibleRect(*i);
        if (usable(rect) && rect.contains(point)) return &*i;
    }
    return nullptr;
}
Rect VideoOverlay::partRect(const Hud& hud, Part part) const {
    auto layout = VideoHudLayout::compute(hud.frame, hud.resting());
    switch (part) {
    case Part::Canvas: return hud.frame;
    case Part::Hide: return layout.hide;
    case Part::Fullscreen: return layout.fullscreen;
    case Part::Pip: return layout.pip;
    case Part::Back10: return layout.back10;
    case Part::Play: return layout.play;
    case Part::Forward10: return layout.forward10;
    case Part::Pill: return layout.pill;
    case Part::Scrub: return layout.scrubTrack.inset(-6, -10);
    case Part::Mute: return layout.volumeButton.inset(-4);
    case Part::VolumeSlider: return layout.volumePopover;
    default: return {};
    }
}
VideoOverlay::Part VideoOverlay::hit(const Hud& hud, Vec2 point) const {
    if (!hud.chromeHidden) {
        const auto l = VideoHudLayout::compute(hud.frame, hud.resting());
        if (hud.popover.value > .1f && l.volumePopover.contains(point)) return Part::VolumeSlider;
        if (hud.secondary.value > .1f) {
            if (l.pill.contains(point)) {
                if (l.volumeButton.inset(-4).contains(point)) return Part::Mute;
                if (l.scrubTrack.inset(-6, -10).contains(point)) return Part::Scrub;
                return Part::Pill;
            }
            if (l.forward10.contains(point)) return Part::Forward10;
        }
        if (l.play.contains(point)) return Part::Play;
        if (hud.secondary.value > .1f) {
            if (l.back10.contains(point)) return Part::Back10;
            if (l.pip.contains(point)) return Part::Pip;
            if (l.showFullscreen && l.fullscreen.contains(point)) return Part::Fullscreen;
            if (l.hide.contains(point)) return Part::Hide;
        }
    }
    return Part::Canvas;
}

void VideoOverlay::showChrome(Hud& hud, bool show) {
    if (hud.chromeHidden == !show) return;
    hud.chromeHidden = !show;
    hud.chrome.set(show ? 1.f : 0.f, .20f, reducedMotion);
    if (!show) updatePopover(hud);
}
void VideoOverlay::scheduleAutoHide(Hud& hud, double delay) {
    hud.autoHideAt.reset();
    if (hud.manualHidden) { showChrome(hud, false); return; }
    if (hud.state.paused || hud.hoveringControl || hud.scrubbing || hud.draggingVolume || hud.hoveringVolPop) {
        showChrome(hud, true);
        return;
    }
    hud.autoHideAt = time_ + delay;
}
void VideoOverlay::setManualHidden(Hud& hud, bool hidden) {
    hud.manualHidden = hidden;
    if (hidden) {
        hud.autoHideAt.reset(); hud.hoveringVolIcon = hud.hoveringVolPop = false;
        updatePopover(hud);
        showChrome(hud, false);
    } else {
        showChrome(hud, true);
        scheduleAutoHide(hud, 2.0);
    }
}
void VideoOverlay::updatePopover(Hud& hud) {
    const bool show = (hud.hoveringVolIcon || hud.hoveringVolPop || hud.draggingVolume) && !hud.chromeHidden;
    if (show) {
        hud.volumeCloseAt.reset();
        hud.popover.set(1, .14f, reducedMotion);
    } else if (!hud.volumeCloseAt && hud.popover.target > 0) {
        hud.volumeCloseAt = time_ + .14;
    }
}
void VideoOverlay::updateResting(Hud& hud) { hud.secondary.set(hud.resting() ? 0.f : 1.f, .18f, reducedMotion); }
void VideoOverlay::updateHover(Hud& hud, bool inside, Vec2 mouse, bool moved) {
    if (!inside) {
        const bool wasInside = hud.hoveringHUD;
        hud.hoveringHUD = hud.hoveringControl = hud.hoveringVolIcon = hud.hoveringVolPop = false;
        hud.hovered = Part::None;
        updatePopover(hud);
        updateResting(hud);
        if (wasInside && !hud.state.paused && !hud.scrubbing && !hud.draggingVolume) scheduleAutoHide(hud, .35);
        return;
    }
    const bool entered = !hud.hoveringHUD;
    hud.hoveringHUD = true;
    if (!hud.manualHidden && (entered || (moved && !hud.state.paused))) {
        showChrome(hud, true);
        scheduleAutoHide(hud, 2.0);
    }
    const auto l = VideoHudLayout::compute(hud.frame, hud.resting());
    hud.hoveringVolIcon = !hud.chromeHidden && hud.secondary.target > 0 && l.volumeButton.inset(-4, -6).contains(mouse);
    hud.hoveringVolPop = !hud.chromeHidden && hud.popover.target > 0 && l.volumePopover.inset(-6, -12).contains(mouse);
    updatePopover(hud);
    auto hovered = hit(hud, mouse);
    bool onControl = hovered != Part::None && hovered != Part::Canvas;
    hud.hovered = hovered;
    if (onControl != hud.hoveringControl) {
        hud.hoveringControl = onControl;
        if (onControl) {
            hud.autoHideAt.reset();
            if (!hud.manualHidden) showChrome(hud, true);
        } else scheduleAutoHide(hud, 1.0);
    }
    updateResting(hud);
}
void VideoOverlay::resetCapture() {
    if (!capture_) return;
    if (auto* hud = find(capture_->tab, capture_->video)) {
        if (hud->scrubbing || hud->draggingVolume) {
            hud->scrubbing = hud->draggingVolume = false;
            updatePopover(*hud); updateResting(*hud); scheduleAutoHide(*hud, 1.8);
        }
    }
    capture_.reset();
}
void VideoOverlay::emit(const Hud& hud, const std::string& command, std::optional<double> value) {
    if (onVideoCommand) {
        const auto tab = hud.tab, video = hud.video;
        onVideoCommand(tab, video, command, value);
    }
}
void VideoOverlay::seek(Hud& hud, Vec2 mouse) {
    const auto track = VideoHudLayout::compute(hud.frame, hud.resting()).scrubTrack;
    if (track.w <= 1) return;
    hud.progress = std::clamp(double(mouse.x - track.x) / track.w, 0., 1.);
    emit(hud, "seekTo", hud.progress);
}
void VideoOverlay::volume(Hud& hud, Vec2 mouse) {
    const auto track = VideoHudLayout::compute(hud.frame, hud.resting()).volumeTrack;
    if (track.h <= 1) return;
    hud.volume = std::clamp(double(track.bottom() - mouse.y) / track.h, 0., 1.);
    emit(hud, "setVolume", hud.volume);
}

bool VideoOverlay::input(const InputEvent& e) {
    using E = InputEvent;
    if (e.type == E::Scroll || e.type == E::KeyDown || e.type == E::Magnify || e.type == E::Swipe) return false;
    if (e.type == E::FocusLost || e.type == E::Cancel || e.type == E::PointerLeave) {
        if (e.type != E::PointerLeave) resetCapture();
        for (auto& hud : huds_) if (visible(hud)) updateHover(hud, false, {}, false);
        return false;
    }
    const Vec2 point{e.x, e.y};
    auto* target = underPointer(point);
    if (e.type == E::MouseMove || e.type == E::MouseDown || e.type == E::MouseUp) {
        for (auto& hud : huds_) if (visible(hud)) updateHover(hud, &hud == target, point, e.type == E::MouseMove);
    }
    if (e.type == E::MouseMove && capture_) {
        if (auto* hud = find(capture_->tab, capture_->video)) {
            if (capture_->part == Part::Scrub) seek(*hud, point);
            else if (capture_->part == Part::VolumeSlider) volume(*hud, point);
            else if (!partRect(*hud, capture_->part).contains(point)) capture_->armed = false;
            return true;
        }
        resetCapture();
    }
    if (e.type == E::MouseDown && target) {
        resetCapture();
        const auto part = hit(*target, point);
        if (part == Part::Canvas) {
            if (e.clickCount == 2) emit(*target, "fullscreen");
            else if (target->chromeHidden) {
                target->manualHidden = false;
                showChrome(*target, true);
                updateResting(*target);
                scheduleAutoHide(*target, 2.2);
            } else setManualHidden(*target, true);
            return true;
        }
        capture_ = Capture{target->tab, target->video, part};
        if (part == Part::Scrub) {
            target->scrubbing = true; target->autoHideAt.reset(); updateResting(*target);
            seek(*target, point);
        } else if (part == Part::VolumeSlider) {
            target->draggingVolume = true; target->autoHideAt.reset(); updateResting(*target);
            volume(*target, point);
        }
        return true;
    }
    if (e.type == E::MouseUp && capture_) {
        const auto capture = *capture_;
        capture_.reset();
        auto* hud = find(capture.tab, capture.video);
        if (!hud) return true;
        if (capture.part == Part::Scrub || capture.part == Part::VolumeSlider) {
            hud->scrubbing = hud->draggingVolume = false;
            updatePopover(*hud); updateResting(*hud); scheduleAutoHide(*hud, 1.8);
            if (capture.part == Part::Scrub) seek(*hud, point); else volume(*hud, point);
        } else if (capture.armed && partRect(*hud, capture.part).contains(point)) {
            switch (capture.part) {
            case Part::Hide: setManualHidden(*hud, true); break;
            case Part::Fullscreen: emit(*hud, "fullscreen"); break;
            case Part::Pip: emit(*hud, "pip"); break;
            case Part::Back10: scheduleAutoHide(*hud, 2.0); emit(*hud, "seekBy", -10); break;
            case Part::Play: scheduleAutoHide(*hud, 2.0); emit(*hud, "togglePlay"); break;
            case Part::Forward10: scheduleAutoHide(*hud, 2.0); emit(*hud, "seekBy", 10); break;
            case Part::Mute: scheduleAutoHide(*hud, 2.0); emit(*hud, "toggleMute"); break;
            default: break;
            }
        }
        return true;
    }
    return target && (e.type == E::MouseMove || e.type == E::MouseUp);
}

void VideoOverlay::tick(float dt) {
    dt = std::max(0.f, dt);
    time_ += dt;
    for (auto& hud : huds_) {
        if (hud.autoHideAt && time_ >= *hud.autoHideAt) {
            hud.autoHideAt.reset();
            if (!hud.state.paused && !hud.hoveringControl && !hud.scrubbing && !hud.draggingVolume && !hud.hoveringVolPop)
                showChrome(hud, false);
        }
        if (hud.volumeCloseAt && time_ >= *hud.volumeCloseAt) {
            hud.volumeCloseAt.reset();
            if (!(hud.hoveringVolIcon || hud.hoveringVolPop || hud.draggingVolume) || hud.chromeHidden)
                hud.popover.set(0, .14f, reducedMotion);
        }
        hud.chrome.step(dt); hud.secondary.step(dt); hud.popover.step(dt);
    }
}

void VideoOverlay::draw(const ElementContext& ctx, DrawList& out) const {
    auto dark = ctx;
    dark.darkMode = true;
    for (const auto& hud : huds_) {
        if (!visible(hud) || hud.chrome.value <= .001f) continue;
        const auto region = visibleRect(hud);
        if (!usable(region)) continue;
        const auto l = VideoHudLayout::compute(hud.frame, hud.resting());
        const float chromeAlpha = hud.chrome.value;
        const float secondaryAlpha = chromeAlpha * hud.secondary.value;
        const float volumeAlpha = chromeAlpha * hud.popover.value;
        auto glass = [&](Rect r, float radius, float opacity, float tint, float scale = 1.f) {
            if (!usable(r) || opacity <= .001f) return;
            auto cmd = makeGlassCmd(dark, r, radius, GlassVariant::Clear, Vec4::rgba(.16f,.16f,.16f,tint), clip(region), 0, 0, 0, scale);
            cmd.transparency = 1.f - (1.f - cmd.transparency) * opacity;
            out.glassOverlay.push_back(cmd);
        };
        auto fill = [&](Rect r, float radius, float alpha) {
            if (usable(r) && alpha > .001f) out.uiOverlayRects.push_back(makeRectCmd(dark, r, radius, Vec4::rgba(1,1,1,alpha), {}, 0, {}, 0, 0, clip(region)));
        };
        auto symbol = [&](std::string name, Rect r, float size, float opacity, FontWeight weight, float scale = 1.f, float xOffset = 0.f) {
            if (!usable(r) || opacity <= .001f) return;
            putTextCmd(dark, out, "sf:" + name, r.center().x + xOffset, r.center().y, size, weight,
                       Vec4::rgba(1,1,1,opacity), 1, 2, clip(region), scale);
        };
        auto circle = [&](Part part, Rect r, const char* icon, float opacity, FontWeight weight) {
            float scale = 1;
            if (!reducedMotion) {
                if (capture_ && capture_->tab == hud.tab && capture_->video == hud.video && capture_->part == part && capture_->armed) scale = .93f;
                else if (hud.hovered == part) scale = 1.06f;
            }
            const float side = std::max(20.f, std::min(r.w, r.h));
            glass(r, side / 2, opacity, .24f, scale);
            const float offset = std::string_view(icon) == "play.fill" ? std::round(side * .56f * .06f) : 0.f;
            symbol(icon, r, std::max(10.f, std::round(side * .44f)), opacity * .96f, weight, scale, offset);
        };
        circle(Part::Hide, l.hide, "xmark", secondaryAlpha, FontWeight::Bold);
        if (l.showFullscreen) circle(Part::Fullscreen, l.fullscreen, "arrow.up.left.and.arrow.down.right", secondaryAlpha, FontWeight::Semibold);
        circle(Part::Pip, l.pip, "pip.enter", secondaryAlpha, FontWeight::Semibold);
        circle(Part::Back10, l.back10, "gobackward.10", secondaryAlpha, FontWeight::Semibold);
        circle(Part::Play, l.play, hud.state.paused ? "play.fill" : "pause.fill", chromeAlpha, FontWeight::Bold);
        circle(Part::Forward10, l.forward10, "goforward.10", secondaryAlpha, FontWeight::Semibold);
        glass(l.pill, l.pill.h / 2, secondaryAlpha, .24f);
        fill(l.scrubTrack, l.scrubTrack.h / 2, secondaryAlpha * .28f);
        Rect progress = l.scrubTrack;
        progress.w = std::round(progress.w * float(hud.progress));
        fill(progress, progress.h / 2, secondaryAlpha * .96f);
        if (l.showTimes && secondaryAlpha > .001f) {
            putTextCmd(dark, out, formatVideoTime(hud.state.currentTime), l.currentLabel.center().x, l.currentLabel.center().y,
                       11, FontWeight::Medium, Vec4::rgba(1,1,1,.92f*secondaryAlpha), 1, 2, clip(region));
            putTextCmd(dark, out, formatVideoTime(hud.state.duration), l.durationLabel.center().x, l.durationLabel.center().y,
                       11, FontWeight::Medium, Vec4::rgba(1,1,1,.92f*secondaryAlpha), 1, 2, clip(region));
        }
        const bool muted = hud.state.muted || hud.state.volume <= .001;
        symbol(muted ? "speaker.slash.fill" : "speaker.wave.2.fill", l.volumeButton,
               std::clamp(l.pill.h * .42f, 10.5f, 13.5f), secondaryAlpha * .94f * (muted ? .55f : 1.f), FontWeight::Medium);
        glass(l.volumePopover, l.volumePopover.w / 2, volumeAlpha, .34f);
        fill(l.volumeTrack, l.volumeTrack.w / 2, volumeAlpha * .28f);
        Rect volumeFill = l.volumeTrack;
        volumeFill.h = std::round(volumeFill.h * float(hud.volume));
        volumeFill.y = l.volumeTrack.bottom() - volumeFill.h;
        fill(volumeFill, volumeFill.w / 2, volumeAlpha * .96f);
    }
}

} // namespace safarium
