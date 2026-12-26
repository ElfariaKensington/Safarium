#include "pip_overlay.hpp"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <sstream>

namespace safarium {
using namespace lg;

namespace {

bool usableRect(Rect r) {
    return r.w > 0.f && r.h > 0.f &&
           std::isfinite(r.x) && std::isfinite(r.y) &&
           std::isfinite(r.right()) && std::isfinite(r.bottom());
}

Rect centeredSquare(float cx, float cy, float side) {
    return {cx - side * 0.5f, cy - side * 0.5f, side, side};
}

bool pointInCircle(Vec2 p, Rect r) {
    const float rad = std::min(r.w, r.h) * 0.5f;
    const Vec2 c = r.center();
    const float dx = p.x - c.x;
    const float dy = p.y - c.y;
    return (dx * dx + dy * dy) <= (rad * rad);
}

std::string formatMinutesSeconds(double sec) {
    if (!std::isfinite(sec) || sec < 0.0 ||
        sec >= double(std::numeric_limits<int64_t>::max() / 2)) {
        return "0:00";
    }
    const auto total = static_cast<int64_t>(std::floor(sec + 0.0001));
    const auto minutes = total / 60;
    const auto seconds = total % 60;
    std::ostringstream oss;
    oss << minutes << ':' << std::setw(2) << std::setfill('0') << seconds;
    return oss.str();
}

float stepTowards(float current, float target, float speed, float dt, bool reduced) {
    if (reduced || dt <= 0.f) return target;
    const float alpha = 1.f - std::exp(-speed * dt);
    const float next = current + (target - current) * alpha;
    return std::abs(next - target) < 0.002f ? target : next;
}

} // namespace

std::string formatPipElapsedTime(double seconds) {
    return formatMinutesSeconds(seconds);
}

std::string formatPipRemainingTime(double currentTime, double duration) {
    if (!std::isfinite(duration) || duration <= 0.0) return "0:00";
    const double cur = std::isfinite(currentTime) ? std::max(0.0, currentTime) : 0.0;
    const double rem = std::max(0.0, duration - cur);
    // UTF-8 Unicode minus sign (−, U+2212) matches macOS Picture in Picture countdown typography.
    return std::string("\xE2\x88\x92") + formatMinutesSeconds(rem);
}

PipGlassPrismConfig PipGlassPrismConfig::preset(Surface surface) {
    PipGlassPrismConfig cfg;
    const auto shine = GlassShine::defaults(true);
    switch (surface) {
        case Surface::PlayLens:
            cfg.refractionAmount      = 30.0f;
            cfg.refractionHeight      = 17.5f;
            cfg.dispersion            = 1.95f;
            cfg.blurMix               = 0.20f;
            cfg.saturation            = 1.24f;
            cfg.faceWhite             = 0.95f;
            cfg.faceBlack             = 0.030f;
            cfg.maxLuma               = 0.90f;
            cfg.rimHighlightAmount    = 0.20f;
            cfg.rimSpreadRad          = 1.72f;
            cfg.bleedAmount           = 0.36f;
            cfg.shadowOffsetY         = 2.5f;
            cfg.shadowBlur            = 12.0f;
            cfg.shadowAlpha           = 0.30f;
            cfg.fillColor             = Vec4::rgba(0.11f, 0.11f, 0.13f, 0.34f);
            cfg.hdrHoverShine         = shine.hover;
            cfg.hdrPressShine         = shine.press;
            cfg.hdrMaxHeadroom        = 2.0f;
            cfg.hdrRestingExposure    = 1.0f;
            cfg.hdrRestingRimStrength = 0.0f;
            break;

        case Surface::SkipLens:
            cfg.refractionAmount      = 24.0f;
            cfg.refractionHeight      = 14.5f;
            cfg.dispersion            = 1.70f;
            cfg.blurMix               = 0.20f;
            cfg.saturation            = 1.22f;
            cfg.faceWhite             = 0.95f;
            cfg.faceBlack             = 0.030f;
            cfg.maxLuma               = 0.90f;
            cfg.rimHighlightAmount    = 0.18f;
            cfg.rimSpreadRad          = 1.72f;
            cfg.bleedAmount           = 0.34f;
            cfg.shadowOffsetY         = 2.0f;
            cfg.shadowBlur            = 10.0f;
            cfg.shadowAlpha           = 0.28f;
            cfg.fillColor             = Vec4::rgba(0.11f, 0.11f, 0.13f, 0.35f);
            cfg.hdrHoverShine         = shine.hover;
            cfg.hdrPressShine         = shine.press;
            cfg.hdrMaxHeadroom        = 2.0f;
            cfg.hdrRestingExposure    = 1.0f;
            cfg.hdrRestingRimStrength = 0.0f;
            break;

        case Surface::CornerLens:
            cfg.refractionAmount      = 20.0f;
            cfg.refractionHeight      = 11.5f;
            cfg.dispersion            = 1.45f;
            cfg.blurMix               = 0.20f;
            cfg.saturation            = 1.20f;
            cfg.faceWhite             = 0.95f;
            cfg.faceBlack             = 0.030f;
            cfg.maxLuma               = 0.88f;
            cfg.rimHighlightAmount    = 0.16f;
            cfg.rimSpreadRad          = 1.75f;
            cfg.bleedAmount           = 0.30f;
            cfg.shadowOffsetY         = 1.5f;
            cfg.shadowBlur            = 8.0f;
            cfg.shadowAlpha           = 0.26f;
            cfg.fillColor             = Vec4::rgba(0.11f, 0.11f, 0.13f, 0.38f);
            cfg.hdrHoverShine         = shine.hover;
            cfg.hdrPressShine         = shine.press;
            cfg.hdrMaxHeadroom        = 2.0f;
            cfg.hdrRestingExposure    = 1.0f;
            cfg.hdrRestingRimStrength = 0.0f;
            break;

        case Surface::ScrubberPill:
            cfg.refractionAmount      = 22.0f;
            cfg.refractionHeight      = 13.0f;
            cfg.dispersion            = 1.35f;
            cfg.blurMix               = 0.26f;
            cfg.saturation            = 1.18f;
            cfg.faceWhite             = 0.94f;
            cfg.faceBlack             = 0.025f;
            cfg.maxLuma               = 0.86f;
            cfg.rimHighlightAmount    = 0.15f;
            cfg.rimSpreadRad          = 1.85f;
            cfg.bleedAmount           = 0.24f;
            cfg.shadowOffsetY         = 2.0f;
            cfg.shadowBlur            = 10.0f;
            cfg.shadowAlpha           = 0.28f;
            cfg.fillColor             = Vec4::rgba(0.10f, 0.10f, 0.12f, 0.44f);
            cfg.hdrHoverShine         = shine.hover;
            cfg.hdrPressShine         = shine.press;
            cfg.hdrMaxHeadroom        = 2.0f;
            cfg.hdrRestingExposure    = 1.0f;
            cfg.hdrRestingRimStrength = 0.0f;
            break;

        case Surface::TuckTab:
            cfg.refractionAmount      = 18.0f;
            cfg.refractionHeight      = 11.0f;
            cfg.dispersion            = 1.25f;
            cfg.blurMix               = 0.55f;
            cfg.saturation            = 1.10f;
            cfg.faceWhite             = 0.65f;
            cfg.faceBlack             = 0.00f;
            cfg.maxLuma               = 0.55f;
            cfg.rimHighlightAmount    = 0.14f;
            cfg.rimSpreadRad          = 1.90f;
            cfg.bleedAmount           = 0.16f;
            cfg.shadowOffsetY         = 2.0f;
            cfg.shadowBlur            = 12.0f;
            cfg.shadowAlpha           = 0.38f;
            cfg.fillColor             = Vec4::rgba(0.12f, 0.12f, 0.13f, 0.76f);
            cfg.hdrHoverShine         = shine.hover;
            cfg.hdrPressShine         = shine.press;
            cfg.hdrMaxHeadroom        = 2.0f;
            cfg.hdrRestingExposure    = 1.0f;
            cfg.hdrRestingRimStrength = 0.0f;
            break;
    }
    return cfg;
}

GlassCmdGPU PipGlassPrismConfig::makeCmd(const ElementContext& ctx, Rect rect, float radius,
                                         float opacity, float hoverAmt, float pressAmt,
                                         float scale, Vec4 clip) const {
    ElementContext prismCtx = ctx;
    prismCtx.darkMode = true;
    prismCtx.windowActive = true;
    prismCtx.retainInactiveGlass = true;

    GlassCmdGPU cmd = makeGlassCmd(prismCtx, rect, radius, GlassVariant::Clear, tintColor,
                                   clip, hoverAmt, pressAmt, 0.f, scale);

    // Proportionally scale refraction bevel on smaller resized PiP windows so
    // the lens never collapses or over-samples outside thin controls.
    const float minSide = std::max(16.f, std::min(rect.w, rect.h));
    const float bevelScale = clampf(minSide / 34.f, 0.58f, 1.35f);

    cmd.refractionAmount      = refractionAmount * clampf(bevelScale, 0.65f, 1.15f) * ctx.optRefract;
    cmd.refractionHeight      = std::min(minSide * 0.48f, refractionHeight * ctx.optBevel);
    cmd.dispersion            = dispersion + ctx.optDispersion;
    cmd.blurMix               = clampf(blurMix * ctx.optBlur, 0.02f, 1.0f);
    cmd.saturation            = saturation * ctx.optSaturation;
    cmd.faceWhite             = faceWhite;
    cmd.faceBlack             = faceBlack;
    cmd.maxLuma               = maxLuma;
    cmd.rimHighlightAmount    = rimHighlightAmount * ctx.optRim;
    cmd.rimSpreadRad          = rimSpreadRad;
    cmd.bleedAmount           = bleedAmount;
    cmd.shadowOffsetY         = shadowOffsetY;
    cmd.shadowBlur            = shadowBlur;
    cmd.shadowAlpha           = clampf(shadowAlpha * ctx.optShadow, 0.f, 1.f);
    cmd.fillColor             = fillColor;
    cmd.fillColor.w           = clampf(fillColor.w * ctx.optFillAlpha, 0.f, 0.95f);
    cmd.tintColor             = tintColor;
    cmd.hdrHoverShine         = ctx.enableHoverHdrShine ? hdrHoverShine : 0.f;
    cmd.hdrPressShine         = ctx.enablePressHdrShine ? hdrPressShine : 0.f;
    cmd.hdrMaxHeadroom        = std::max(1.0f, hdrMaxHeadroom);
    if (cmd.hdrDisplayHeadroom > 1.02f) {
        cmd.hdrMaxHeadroom = toolbarGlassCeiling(cmd, GlassShine::pressedExposure);
    }
    cmd.hoverRimBias          = 0.92f;
    cmd.hdrRestingExposure    = std::max(1.0f, hdrRestingExposure);
    cmd.hdrRestingRimStrength = clampf(hdrRestingRimStrength, 0.f, 1.f);
    cmd.transparency          = 1.f - clampf(opacity, 0.f, 1.f);
    return cmd;
}

PipHudLayout PipHudLayout::compute(Rect r, bool liveStream) {
    PipHudLayout l{};
    if (!usableRect(r)) return l;

    const float dim = std::min(r.w, r.h);
    l.cornerRadius = std::round(std::clamp(dim * 0.09f, 16.f, 26.f));
    l.pad          = std::round(std::clamp(dim * 0.028f, 6.f, 10.f));

    // Exact macOS 26/27 PiP concentric dimensions (at 514x289: sm=34, md=48, lg=64, gap=20, pillH=34).
    const float sm    = std::round(std::clamp(dim * 0.118f, 24.f, 36.f));
    const float md    = std::round(std::clamp(dim * 0.166f, 32.f, 50.f));
    const float lgBtn = std::round(std::clamp(dim * 0.221f, 44.f, 66.f));
    const float gap   = std::round(std::clamp(r.w * 0.039f, 10.f, 24.f));
    const float pillH = sm;

    l.closeButton  = {r.x + l.pad, r.y + l.pad, sm, sm};
    l.returnButton = {r.right() - l.pad - sm, r.y + l.pad, sm, sm};

    const float cy = std::round(r.y + r.h * 0.5f);
    l.play = centeredSquare(r.center().x, cy, lgBtn);

    l.showSkipButtons = (r.w >= 250.f && r.h >= 140.f);
    if (l.showSkipButtons) {
        l.back10    = {l.play.x - gap - md, cy - md * 0.5f, md, md};
        l.forward10 = {l.play.right() + gap, cy - md * 0.5f, md, md};
    }

    l.showScrubber = !liveStream && r.w >= 180.f && r.h >= 115.f;
    if (l.showScrubber) {
        const float pillW = std::max(80.f, r.w - l.pad * 2.f);
        l.pill = {r.x + l.pad, r.bottom() - l.pad - pillH, pillW, pillH};

        const float trackH = std::clamp(std::round(pillH * 0.235f), 5.f, 8.f);
        const float trackY = l.pill.center().y - trackH * 0.5f;

        l.showTimes = (pillW >= 240.f);
        if (l.showTimes) {
            const float edgeInset = 15.f;
            const float leftLabelW = 28.f;
            const float rightLabelW = 46.f;
            const float labelGap = 8.f;
            l.elapsedLabel   = {l.pill.x + edgeInset, l.pill.y, leftLabelW, pillH};
            l.remainingLabel = {l.pill.right() - edgeInset - rightLabelW, l.pill.y, rightLabelW, pillH};
            const float tx0 = l.elapsedLabel.right() + labelGap;
            const float tx1 = l.remainingLabel.x - labelGap;
            l.scrubTrack = {tx0, trackY, std::max(24.f, tx1 - tx0), trackH};
        } else {
            const float insetX = 14.f;
            l.scrubTrack = {l.pill.x + insetX, trackY, std::max(24.f, pillW - insetX * 2.f), trackH};
        }
        l.scrubHitRect = {l.scrubTrack.x - 6.f, l.pill.y, l.scrubTrack.w + 12.f, l.pill.h};
    }
    return l;
}

void PipOverlay::Tween::set(float dst, float seconds, bool reduced) {
    if (target == dst && !reduced) return;
    start = value;
    target = dst;
    elapsed = 0.f;
    duration = reduced ? 0.f : seconds;
    if (duration <= 0.f) value = target;
}

void PipOverlay::Tween::step(float dt) {
    if (value == target) return;
    elapsed = std::min(duration, elapsed + std::max(0.f, dt));
    const float t = duration > 0.f ? (elapsed / duration) : 1.f;
    value = lerpf(start, target, t * t * (3.f - 2.f * t));
}

void PipOverlay::setPlaybackState(const PipPlaybackState& state) {
    state_ = state;
    if (!scrubbing_) {
        scrubProgress_ = state_.progress();
    }
}

void PipOverlay::setTuckSide(PipTuckSide side) {
    if (tuckSide_ == side) return;
    tuckSide_ = side;
    captured_ = Part::None;
    captureArmed_ = false;
    scrubbing_ = false;
    hovered_ = Part::None;
    hoverAnim_.fill(0.f);
    pressAnim_.fill(0.f);
    for (auto& st : interactions_) st.reset();
    if (side == PipTuckSide::None) {
        revealControls(2.0);
    }
}

void PipOverlay::revealControls(double autoHideDelay) {
    chrome_.set(1.f, 0.16f, reducedMotion);
    chromeOpacity_ = chrome_.value;
    if (autoHideDelay > 0.0) {
        scheduleAutoHide(autoHideDelay);
    } else {
        autoHideAt_.reset();
    }
}

void PipOverlay::hideControlsImmediately() {
    autoHideAt_.reset();
    chrome_.set(0.f, 0.f, true);
    chromeOpacity_ = 0.f;
}

bool PipOverlay::isAnimating() const {
    if (chrome_.active() || autoHideAt_.has_value()) return true;
    for (size_t i = 0; i < kPartCount; ++i) {
        const float hTarget = (hovered_ == static_cast<Part>(i)) ? 1.f : 0.f;
        const float pTarget = (captured_ == static_cast<Part>(i) && captureArmed_) ? 1.f : 0.f;
        if (std::abs(hoverAnim_[i] - hTarget) > 0.004f || std::abs(pressAnim_[i] - pTarget) > 0.004f ||
            interactions_[i].moving()) {
            return true;
        }
    }
    return false;
}

PipHudLayout PipOverlay::currentLayout() const {
    return PipHudLayout::compute(bounds_, state_.liveStream);
}

Rect PipOverlay::partRect(const PipHudLayout& l, Part part) const {
    switch (part) {
        case Part::Close:       return l.closeButton;
        case Part::ReturnToTab: return l.returnButton;
        case Part::Back10:      return l.back10;
        case Part::Play:        return l.play;
        case Part::Forward10:   return l.forward10;
        case Part::Scrub:       return l.scrubHitRect;
        case Part::Pill:        return l.pill;
        case Part::TuckTab:     return bounds_;
        case Part::None:        return {};
    }
    return {};
}

PipOverlay::Part PipOverlay::hitTest(Vec2 point) const {
    if (tuckSide_ != PipTuckSide::None) {
        return bounds_.contains(point) ? Part::TuckTab : Part::None;
    }
    if (chromeOpacity_ <= 0.05f) return Part::None;
    const auto l = currentLayout();
    if (pointInCircle(point, l.closeButton))  return Part::Close;
    if (pointInCircle(point, l.returnButton)) return Part::ReturnToTab;
    if (pointInCircle(point, l.play))         return Part::Play;
    if (l.showSkipButtons) {
        if (pointInCircle(point, l.back10))    return Part::Back10;
        if (pointInCircle(point, l.forward10)) return Part::Forward10;
    }
    if (l.showScrubber && l.pill.contains(point)) {
        if (l.scrubHitRect.contains(point)) return Part::Scrub;
        return Part::Pill;
    }
    return Part::None;
}

bool PipOverlay::hitControl(Vec2 point) const {
    return hitTest(point) != Part::None;
}

void PipOverlay::scheduleAutoHide(double delay) {
    if (scrubbing_ || (hovered_ != Part::None && hovered_ != Part::TuckTab)) {
        autoHideAt_.reset();
        return;
    }
    autoHideAt_ = time_ + delay;
}

void PipOverlay::seekAt(const PipHudLayout& l, float x) {
    if (!l.showScrubber || l.scrubTrack.w <= 1.f) return;
    const double p = std::clamp(double((x - l.scrubTrack.x) / l.scrubTrack.w), 0.0, 1.0);
    scrubProgress_ = p;
    if (std::isfinite(state_.duration) && state_.duration > 0.0) {
        state_.currentTime = p * state_.duration;
        if (onSeekAbsolute) onSeekAbsolute(state_.currentTime);
    }
}

bool PipOverlay::input(const InputEvent& e) {
    const Vec2 pt{e.x, e.y};

    if (tuckSide_ != PipTuckSide::None) {
        auto& tuckInt = interactions_[static_cast<size_t>(Part::TuckTab)];
        switch (e.type) {
            case InputEvent::MouseMove:
                lastPointer_ = pt;
                pointerInside_ = bounds_.contains(pt);
                hovered_ = pointerInside_ ? Part::TuckTab : Part::None;
                tuckInt.onPointerMove(pt, pointerInside_, bounds_);
                return false;
            case InputEvent::PointerLeave:
            case InputEvent::Cancel:
                pointerInside_ = false;
                hovered_ = Part::None;
                captured_ = Part::None;
                captureArmed_ = false;
                tuckInt.reset();
                return false;
            case InputEvent::MouseDown:
                if (bounds_.contains(pt)) {
                    lastPointer_ = pt;
                    captured_ = Part::TuckTab;
                    captureArmed_ = true;
                    tuckInt.onPointerDown(pt);
                    return true;
                }
                return false;
            case InputEvent::MouseUp:
                if (captured_ == Part::TuckTab) {
                    const bool fire = captureArmed_ && bounds_.contains(pt);
                    captured_ = Part::None;
                    captureArmed_ = false;
                    tuckInt.onPointerUp(pt, bounds_.contains(pt), bounds_);
                    if (fire && onUntuck) onUntuck();
                    return true;
                }
                return false;
            default:
                return false;
        }
    }

    auto updatePartPointerMove = [&](const PipHudLayout& l) {
        for (size_t i = 1; i < kPartCount; ++i) {
            const Part p = static_cast<Part>(i);
            const Rect r = partRect(l, p);
            const bool inside = pointerInside_ && usableRect(r) &&
                ((p == Part::Close || p == Part::ReturnToTab || p == Part::Play ||
                  p == Part::Back10 || p == Part::Forward10)
                     ? pointInCircle(pt, r)
                     : r.contains(pt));
            interactions_[i].onPointerMove(pt, inside, r);
        }
    };

    switch (e.type) {
        case InputEvent::MouseMove: {
            const bool moved = std::hypot(pt.x - lastPointer_.x, pt.y - lastPointer_.y) > 0.5f;
            lastPointer_ = pt;
            pointerInside_ = bounds_.contains(pt);
            const auto l = currentLayout();
            updatePartPointerMove(l);
            if (scrubbing_) {
                seekAt(l, pt.x);
                return true;
            }
            if (pointerInside_ && moved) {
                chrome_.set(1.f, 0.16f, reducedMotion);
                chromeOpacity_ = std::max(chromeOpacity_, chrome_.value);
            }
            hovered_ = pointerInside_ ? hitTest(pt) : Part::None;
            if (captured_ != Part::None) {
                if (captured_ == Part::Close || captured_ == Part::ReturnToTab ||
                    captured_ == Part::Play || captured_ == Part::Back10 || captured_ == Part::Forward10) {
                    captureArmed_ = pointInCircle(pt, partRect(l, captured_));
                } else {
                    captureArmed_ = partRect(l, captured_).contains(pt);
                }
                return true;
            }
            if (pointerInside_) {
                if (hovered_ != Part::None) autoHideAt_.reset();
                else if (moved) scheduleAutoHide(2.2);
            }
            return false;
        }

        case InputEvent::PointerLeave:
        case InputEvent::Cancel:
        case InputEvent::FocusLost: {
            if (e.type == InputEvent::FocusLost) return false; // Non-activating panel stays responsive!
            pointerInside_ = false;
            hovered_ = Part::None;
            if (!scrubbing_) {
                captured_ = Part::None;
                captureArmed_ = false;
                for (auto& st : interactions_) st.reset();
                autoHideAt_.reset();
                chrome_.set(0.f, 0.24f, reducedMotion);
            }
            return false;
        }

        case InputEvent::MouseDown: {
            lastPointer_ = pt;
            pointerInside_ = bounds_.contains(pt);
            if (chromeOpacity_ <= 0.05f) {
                revealControls(2.4);
            }
            const Part hit = hitTest(pt);
            hovered_ = hit;
            if (hit == Part::None) return false;
            captured_ = hit;
            captureArmed_ = true;
            interactions_[static_cast<size_t>(hit)].onPointerDown(pt);
            if (hit == Part::Scrub) {
                interactions_[static_cast<size_t>(Part::Pill)].onPointerDown(pt);
            }
            autoHideAt_.reset();
            if (hit == Part::Scrub) {
                scrubbing_ = true;
                seekAt(currentLayout(), pt.x);
            }
            return true;
        }

        case InputEvent::MouseUp: {
            lastPointer_ = pt;
            if (captured_ == Part::None) return false;
            const auto l = currentLayout();
            const Part part = captured_;
            const bool fire = captureArmed_;
            captured_ = Part::None;
            captureArmed_ = false;
            const Rect r = partRect(l, part);
            const bool inside = usableRect(r) &&
                ((part == Part::Close || part == Part::ReturnToTab || part == Part::Play ||
                  part == Part::Back10 || part == Part::Forward10)
                     ? pointInCircle(pt, r)
                     : r.contains(pt));
            interactions_[static_cast<size_t>(part)].onPointerUp(pt, inside, r);
            if (part == Part::Scrub) {
                interactions_[static_cast<size_t>(Part::Pill)].onPointerUp(pt, l.pill.contains(pt), l.pill);
            }
            if (scrubbing_) {
                seekAt(l, pt.x);
                scrubbing_ = false;
                hovered_ = bounds_.contains(pt) ? hitTest(pt) : Part::None;
                scheduleAutoHide(2.2);
                return true;
            }
            hovered_ = bounds_.contains(pt) ? hitTest(pt) : Part::None;
            if (fire) {
                switch (part) {
                    case Part::Close:
                        if (onClose) onClose();
                        break;
                    case Part::ReturnToTab:
                        if (onReturnToTab) onReturnToTab();
                        break;
                    case Part::Play:
                        state_.paused = !state_.paused;
                        if (onTogglePlay) onTogglePlay();
                        break;
                    case Part::Back10:
                        if (onSeekRelative) onSeekRelative(-10.0);
                        break;
                    case Part::Forward10:
                        if (onSeekRelative) onSeekRelative(10.0);
                        break;
                    case Part::Pill:
                    case Part::Scrub:
                    case Part::TuckTab:
                    case Part::None:
                        break;
                }
            }
            if (hovered_ == Part::None) scheduleAutoHide(2.2);
            return true;
        }

        case InputEvent::KeyDown: {
            if (e.ch == ' ') {
                revealControls(2.0);
                state_.paused = !state_.paused;
                if (onTogglePlay) onTogglePlay();
                return true;
            }
            if (e.keyCode == KeyCode::LeftArrow) {
                revealControls(2.0);
                if (onSeekRelative) onSeekRelative(-10.0);
                return true;
            }
            if (e.keyCode == KeyCode::RightArrow) {
                revealControls(2.0);
                if (onSeekRelative) onSeekRelative(10.0);
                return true;
            }
            if (e.keyCode == KeyCode::Escape) {
                if (onReturnToTab) onReturnToTab();
                return true;
            }
            return false;
        }

        default:
            return false;
    }
}

void PipOverlay::tick(float dt) {
    if (dt < 0.f || !std::isfinite(dt)) return;
    time_ += double(dt);

    if (tuckSide_ == PipTuckSide::None && autoHideAt_ && time_ >= *autoHideAt_) {
        autoHideAt_.reset();
        if (!scrubbing_ && hovered_ == Part::None) {
            chrome_.set(0.f, 0.28f, reducedMotion);
        }
    }

    chrome_.step(dt);
    chromeOpacity_ = chrome_.value;

    for (size_t i = 0; i < kPartCount; ++i) {
        const Part p = static_cast<Part>(i);
        const float hTarget = (hovered_ == p) ? 1.f : 0.f;
        const float pTarget = (captured_ == p && captureArmed_) ? 1.f : 0.f;
        hoverAnim_[i] = stepTowards(hoverAnim_[i], hTarget, 16.f, dt, reducedMotion);
        pressAnim_[i] = stepTowards(pressAnim_[i], pTarget, 22.f, dt, reducedMotion);
        interactions_[i].step(dt, true, reducedMotion, 0.945f, 1.035f);
    }
}

void PipOverlay::draw(const ElementContext& ctx, DrawList& out) const {
    if (!usableRect(bounds_)) return;

    ElementContext dark = ctx;
    dark.darkMode = true;
    dark.windowActive = true;
    dark.retainInactiveGlass = true;
    dark.mouse = lastPointer_;

    const Vec4 clip{bounds_.x, bounds_.y, bounds_.w, bounds_.h};

    if (tuckSide_ != PipTuckSide::None) {
        const size_t idx = static_cast<size_t>(Part::TuckTab);
        const auto& inter = interactions_[idx];
        const float hAmt = std::max(hoverAnim_[idx], inter.effectiveHover(true));
        const float pAmt = std::max(pressAnim_[idx], inter.effectivePress(true));
        const Vec2 offset = inter.effectiveOffset(true, !reducedMotion);
        const Vec2 stretch = inter.effectiveStretch(true, !reducedMotion);
        const float radius = std::min(16.f, bounds_.w * 0.55f);
        Rect tab = bounds_;
        const float bleed = radius + 4.f;
        if (tuckSide_ == PipTuckSide::Right) {
            tab.w += bleed;
        } else {
            tab.x -= bleed;
            tab.w += bleed;
        }
        tab.x += offset.x * 0.6f;
        tab.y += offset.y * 0.6f;
        const auto prism = PipGlassPrismConfig::preset(PipGlassPrismConfig::Surface::TuckTab);
        auto cmd = prism.makeCmd(dark, tab, radius, 1.f, hAmt, pAmt, 1.f, clip);
        inter.applyShinePoint(cmd);
        cmd.shapes[0].stretchX *= stretch.x;
        cmd.shapes[0].stretchY *= stretch.y;
        out.glassOverlay.push_back(cmd);

        const char* glyph = (tuckSide_ == PipTuckSide::Right) ? "sf:chevron.left" : "sf:chevron.right";
        const float iconAlpha = 0.78f + 0.18f * hAmt;
        const float iconScale = reducedMotion ? 1.f : (1.f + 0.05f * hAmt - 0.06f * pAmt);
        putTextCmd(dark, out, glyph, bounds_.center().x + offset.x * 0.6f, bounds_.center().y + offset.y * 0.6f,
                   17.f, FontWeight::Semibold, Vec4::rgba(1.f, 1.f, 1.f, iconAlpha), 1, 2, clip, iconScale);
        return;
    }

    const float alpha = chromeOpacity_;
    if (alpha <= 0.002f) return;

    const auto l = currentLayout();

    auto drawCircleLens = [&](Part part, Rect r, PipGlassPrismConfig::Surface surf,
                              const char* symbol, float iconRatio, FontWeight weight,
                              float xOpticalOffsetRatio = 0.f) {
        if (!usableRect(r)) return;
        const size_t idx = static_cast<size_t>(part);
        const auto& inter = interactions_[idx];
        const float hAmt = std::max(hoverAnim_[idx], inter.effectiveHover(true));
        const float pAmt = std::max(pressAnim_[idx], inter.effectivePress(true));
        const Vec2 offset = inter.effectiveOffset(true, !reducedMotion);
        const Vec2 stretch = inter.effectiveStretch(true, !reducedMotion);
        const float scale = reducedMotion ? 1.f : inter.effectiveScale(true, true);
        const float side = std::max(20.f, std::min(r.w, r.h));

        Rect shifted = r;
        shifted.x += offset.x;
        shifted.y += offset.y;

        const auto prism = PipGlassPrismConfig::preset(surf);
        auto cmd = prism.makeCmd(dark, shifted, side * 0.5f, alpha, hAmt, pAmt, scale, clip);
        inter.applyShinePoint(cmd);
        auto& shape = cmd.shapes[0];
        shape.stretchX *= stretch.x;
        shape.stretchY *= stretch.y;
        if (shape.stretchX > 0.f && shape.stretchY > 0.f) {
            shape.radius = std::min(shape.hx * shape.stretchX, shape.hy * shape.stretchY) /
                           std::min(shape.stretchX, shape.stretchY);
        }
        out.glassOverlay.push_back(cmd);

        const float fontSize = std::max(11.f, std::round(side * iconRatio));
        const float xOff = std::round(fontSize * xOpticalOffsetRatio);
        putTextCmd(dark, out, std::string("sf:") + symbol,
                   shifted.center().x + xOff, shifted.center().y, fontSize, weight,
                   Vec4::rgba(1.f, 1.f, 1.f, 0.96f * alpha), 1, 2, clip, scale);
    };

    // Top-left Close (X) and top-right Return to Tab (pip.exit)
    drawCircleLens(Part::Close, l.closeButton, PipGlassPrismConfig::Surface::CornerLens,
                   "xmark", 0.42f, FontWeight::Medium);
    drawCircleLens(Part::ReturnToTab, l.returnButton, PipGlassPrismConfig::Surface::CornerLens,
                   "pip.exit", 0.44f, FontWeight::Semibold);

    // Center transport cluster (-10s, Play/Pause, +10s)
    if (l.showSkipButtons) {
        drawCircleLens(Part::Back10, l.back10, PipGlassPrismConfig::Surface::SkipLens,
                       "gobackward.10", 0.51f, FontWeight::Medium);
        drawCircleLens(Part::Forward10, l.forward10, PipGlassPrismConfig::Surface::SkipLens,
                       "goforward.10", 0.51f, FontWeight::Medium);
    }
    const bool paused = state_.paused;
    drawCircleLens(Part::Play, l.play, PipGlassPrismConfig::Surface::PlayLens,
                   paused ? "play.fill" : "pause.fill",
                   paused ? 0.51f : 0.48f, FontWeight::Bold,
                   paused ? 0.08f : 0.f);

    // Bottom full-width Glass Prism scrubber capsule
    if (l.showScrubber && usableRect(l.pill)) {
        const size_t scrubIdx = static_cast<size_t>(Part::Scrub);
        const size_t pillIdx  = static_cast<size_t>(Part::Pill);
        const auto& pillInt = interactions_[pillIdx];
        const float hAmt = std::max({hoverAnim_[scrubIdx], hoverAnim_[pillIdx], pillInt.effectiveHover(true)});
        const float pAmt = scrubbing_ ? 1.f : std::max(pressAnim_[scrubIdx], pillInt.effectivePress(true));
        const Vec2 stretch = pillInt.effectiveStretch(true, !reducedMotion);

        const auto pillPrism = PipGlassPrismConfig::preset(PipGlassPrismConfig::Surface::ScrubberPill);
        auto pillCmd = pillPrism.makeCmd(dark, l.pill, l.pill.h * 0.5f, alpha, hAmt, pAmt, 1.f, clip);
        pillInt.applyShinePoint(pillCmd);
        pillCmd.shapes[0].stretchX *= stretch.x;
        pillCmd.shapes[0].stretchY *= stretch.y;
        if (pillCmd.shapes[0].stretchX > 0.f && pillCmd.shapes[0].stretchY > 0.f) {
            pillCmd.shapes[0].radius = std::min(pillCmd.shapes[0].hx * pillCmd.shapes[0].stretchX,
                                                pillCmd.shapes[0].hy * pillCmd.shapes[0].stretchY) /
                                       std::min(pillCmd.shapes[0].stretchX, pillCmd.shapes[0].stretchY);
        }
        out.glassOverlay.push_back(pillCmd);

        const float trackRadius = l.scrubTrack.h * 0.5f;
        const float trackBgAlpha = (0.28f + 0.08f * hAmt) * alpha;
        out.uiOverlayRects.push_back(makeRectCmd(dark, l.scrubTrack, trackRadius,
                                                 Vec4::rgba(1.f, 1.f, 1.f, trackBgAlpha),
                                                 {}, 0.f, {}, 0.f, 0.f, clip));

        const double prog = scrubbing_ ? scrubProgress_ : state_.progress();
        if (prog > 0.0005 && l.scrubTrack.w > 1.f) {
            Rect fill = l.scrubTrack;
            fill.w = std::clamp(float(prog) * l.scrubTrack.w, trackRadius * 1.5f, l.scrubTrack.w);
            const Vec4 fillClip{l.scrubTrack.x, l.scrubTrack.y, l.scrubTrack.w, l.scrubTrack.h};
            const float fillAlpha = (scrubbing_ ? 0.96f : (0.82f + 0.12f * hAmt)) * alpha;
            out.uiOverlayRects.push_back(makeRectCmd(dark, fill, trackRadius,
                                                     Vec4::rgba(1.f, 1.f, 1.f, fillAlpha),
                                                     {}, 0.f, {}, 0.f, 0.f, fillClip));
        }

        if (l.showTimes) {
            const float timeAlpha = (scrubbing_ ? 0.84f : (0.42f + 0.18f * hAmt)) * alpha;
            const Vec4 timeColor = Vec4::rgba(1.f, 1.f, 1.f, timeAlpha);
            const double displayTime = scrubbing_ && std::isfinite(state_.duration) && state_.duration > 0.0
                ? (scrubProgress_ * state_.duration)
                : state_.currentTime;
            putTextCmd(dark, out, formatPipElapsedTime(displayTime),
                       l.elapsedLabel.x, l.elapsedLabel.center().y,
                       11.5f, FontWeight::Medium, timeColor, 0, 2, clip);
            putTextCmd(dark, out, formatPipRemainingTime(displayTime, state_.duration),
                       l.remainingLabel.right(), l.remainingLabel.center().y,
                       11.5f, FontWeight::Medium, timeColor, 2, 2, clip);
        }
    }
}

} // namespace safarium
