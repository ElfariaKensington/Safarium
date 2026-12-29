#include "pull_refresh.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace safarium {
namespace {
using Action = PullRefreshResult::Kind;
using Phase = lg::ScrollPhase;
using Mark = PullRefreshDisplayState::Kind;
constexpr double wheelPause = .16;
constexpr double spinInterval = .1;
constexpr double wheelResponse = 42;
constexpr float tau = 6.283185307f;

float unit(float v) { return std::clamp(v, 0.f, 1.f); }
float smooth(float v) { v = unit(v); return v * v * (3 - 2 * v); }
bool vertical(const lg::InputEvent& e) { return std::abs(e.dy) >= std::abs(e.dx); }
bool available(const PullRefreshMetrics& m) {
    return m.reloadable && m.atTop && !m.canInnerScrollUp && m.scrollY.value_or(0) <= 1;
}

// Rotate the eight short strokes about the actual center. The image is
// immutable once submitted, including while another window is redrawing.
const lg::Image& indicator(const PullRefreshDisplayState& mark, bool dark) {
    constexpr int n = PullRefreshController::spokeCount;
    constexpr int side = 96;
    const bool running = mark.kind == Mark::spinning;
    const int head = running ? int(mark.spinElapsed / spinInterval) % n : -1;
    const int petals = running ? std::clamp(int(std::ceil(n * mark.opacity)), 1, n) : n;
    struct Key {
        int count, head;
        float rotation, progress;
        bool dark;
        bool operator==(const Key&) const = default;
    };
    const Key key{petals, head, mark.rotationRadians, mark.progress, dark};
    static thread_local Key previous{};
    static thread_local lg::Image cached;
    if (cached && key == previous) return cached;
    std::array<uint8_t, side * side * 4> pix{};
    for (int i = 0; i < petals; ++i) {
        const float strength = running ? 1 - ((head - i + n) % n) * .1f :
            mark.progress * std::max(0.f, 1 - i * (1 - mark.progress));
        if (strength == 0) continue;
        const float angle = mark.rotationRadians + i * (tau / n);
        const float ux = std::sin(angle), uy = -std::cos(angle);
        const float cx = side / 2 + 32 * ux, cy = side / 2 + 32 * uy;
        const int radius = 15;
        for (int y = int(cy) - radius; y <= int(cy) + radius; ++y) {
            for (int x = int(cx) - radius; x <= int(cx) + radius; ++x) {
                const float dx = x + .5f - cx, dy = y + .5f - cy;
                const float along = std::clamp(dx * ux + dy * uy, -9.f, 9.f);
                const float a = dx - along * ux, b = dy - along * uy;
                const float coverage = unit(5.5f - std::sqrt(a*a + b*b));
                const auto alpha = static_cast<uint8_t>(std::lround(coverage * strength * 255.f * (dark ? .8f : .55f)));
                const int index = (y * side + x) * 4;
                if (alpha <= pix[index + 3]) continue;
                pix[index] = pix[index + 1] = pix[index + 2] = dark ? alpha : 0;
                pix[index + 3] = alpha;
            }
        }
    }
    cached = lg::Image::fromPixels(side, side, pix, lg::PixelFormat::PremultipliedRGBA8);
    previous = key;
    return cached;
}
} // namespace

PullRefreshDelta PullRefreshController::applyPullDelta(float height, float dy, float viewport) {
    height = std::max(height, 0.f);
    if (!std::isfinite(dy) || !dy) return {height, 0};
    if (dy < 0) return {std::max(0.f, height + dy), std::min(0.f, height + dy)};
    // Keep the first part attached to the pointer. Integrate the remaining
    // distance with increasing tension, independent of event coalescing.
    const float plain = std::min(dy, std::max(0.f, holdOffsetY - height));
    height += plain;
    dy -= plain;
    const double extent = std::max(320.f, viewport);
    const double remaining = 1 - (height - holdOffsetY) / extent;
    const double push = .14 * dy * remaining;
    const float advance = float(remaining * push / (1 + push / extent));
    return {std::min(height + advance, holdOffsetY + .45f * float(extent)), 0};
}

float PullRefreshController::recoilOffset(float from, float to, float velocity, double elapsed) {
    const double t = std::max(0., elapsed);
    const double omega = 14.5;
    const double distance = from - to;
    return float(to + (distance + t * (omega * distance + velocity)) * std::exp(-omega * t));
}

float PullRefreshController::popScale(double elapsed) {
    if (elapsed < 0 || elapsed > .2) return 1;
    const float t = float(elapsed * 5);
    return 1 + .22f * (t < .34f ? smooth(t / .34f) : smooth((1 - t) / .66f));
}

float PullRefreshController::spinAngleRadians(double elapsed) {
    const double t = 2.22 * std::max(0., elapsed);
    return float(spinTargetRadians * (1 - (1 + t) * std::exp(-t)));
}

bool PullRefreshController::isActive() const { return motion_ != Motion::idle; }
bool PullRefreshController::isOwningGesture() const {
    return stroke_.target == Target::refresh || stroke_.target == Target::unwind;
}
bool PullRefreshController::isWheelPull() const { return stroke_.discrete && isOwningGesture(); }
bool PullRefreshController::isScrollingDuringRefresh() const { return scrollThrough_ && isActive(); }

std::string_view PullRefreshController::phaseNameForTesting() const {
    switch (motion_) {
        case Motion::following: return "pulling";
        case Motion::returning: return "recoiling";
        case Motion::working: return "refreshing";
        case Motion::closing: return "dismissing";
        default: return "idle";
    }
}

void PullRefreshController::resetImmediately() {
    auto callback = std::move(onTriggerRefresh);
    *this = PullRefreshController{};
    onTriggerRefresh = std::move(callback);
}

void PullRefreshController::transition(Motion motion, double now, float velocity) {
    travel_ = {now, height_, velocity};
    motion_ = motion;
    // Completion, rejection, renderer failure and timeout all retire a
    // held contact. Its late samples must never move a settled document.
    if (motion == Motion::closing && stroke_.target == Target::refresh)
        stroke_.target = Target::unwind;
    if (motion == Motion::returning) {
        previewHeight_ = std::min(height_, previewHeight_ > 0 ? previewHeight_ : height_);
        previewStart_ = now;
    }
    if (motion == Motion::idle) {
        height_ = previewHeight_ = 0;
        canvas_ = {};
        load_ = Load::none;
        scrollThrough_ = showIndicator_ = false;
    }
}

void PullRefreshController::beginLoad(double now) {
    workBegan_ = now;
    load_ = Load::requested;
    transition(Motion::working, now);
    if (!onTriggerRefresh || !onTriggerRefresh()) {
        showIndicator_ = false;
        transition(Motion::closing, now);
    }
}

void PullRefreshController::finish(double now, bool cancelled) {
    const auto contact = stroke_;
    stroke_ = {};
    if (contact.target == Target::unwind) skipMomentum_ = true;
    if (contact.target != Target::refresh) return;
    skipMomentum_ = true;
    if (motion_ == Motion::working) {
        transition(load_ == Load::completed ? Motion::closing : Motion::working, now);
        return;
    }
    if (motion_ != Motion::following) return;
    assistedReturn_ = contact.assisted;
    if (!cancelled && contact.mayReload && contact.requested >= triggerOffsetY) {
        beginLoad(now);
    } else {
        transition(height_ > 0 && !reduce_ ? Motion::returning : Motion::idle, now);
    }
}

void PullRefreshController::notifyScrollY(float y) {
    lastY_ = y;
    if (motion_ == Motion::following && y > 1) {
        finish(clock_, true);
    }
}

void PullRefreshController::notifyPageLoadingStateChanged(bool loading, double now) {
    if (loading) {
        if (motion_ == Motion::following) finish(now, true);
        if (motion_ == Motion::working) load_ = Load::started;
    } else if (load_ == Load::started) {
        load_ = Load::completed;
        transition(Motion::closing, now);
    }
}

void PullRefreshController::notifyRefreshTerminated() {
    if (motion_ == Motion::working) transition(Motion::closing, clock_);
    else if (motion_ == Motion::following) finish(clock_, true);
}

void PullRefreshController::cancelPendingPull(double now) {
    if (motion_ == Motion::following || motion_ == Motion::working) finish(now, true);
    stroke_ = {};
}

void PullRefreshController::cancelInteraction(double now) {
    cancelPendingPull(now);
    if (motion_ != Motion::working) transition(Motion::idle, now);
    skipMomentum_ = false;
}

void PullRefreshController::advance(double now) {
    clock_ = now;
    const double dt = std::max(0., now - travel_.start);
    switch (motion_) {
        case Motion::idle: return;
        case Motion::following:
            if (stroke_.discrete && !reduce_) {
                const double distance = travel_.from - stroke_.requested;
                const double b = travel_.velocity + wheelResponse * distance;
                const double damping = std::exp(-wheelResponse * dt);
                height_ = float(stroke_.requested + (distance + b * dt) * damping);
                wheelSpeed_ = float((travel_.velocity - wheelResponse * b * dt) * damping);
            }
            return;
        case Motion::working:
            if (stroke_.target != Target::refresh)
                height_ = reduce_ ? holdOffsetY : recoilOffset(travel_.from, holdOffsetY, 0, dt);
            if ((load_ == Load::requested && now - workBegan_ > 10) || now - workBegan_ > 45)
                transition(Motion::closing, now);
            return;
        case Motion::closing:
        case Motion::returning:
            height_ = reduce_ ? 0 : recoilOffset(travel_.from, 0, travel_.velocity, dt);
            if (height_ <= .1f && (travel_.velocity <= 0 || dt > .07))
                transition(Motion::idle, now);
            return;
    }
}

void PullRefreshController::step(double now) {
    if (stroke_.expires && stroke_.expires <= now) {
        const double end = stroke_.expires;
        advance(end);
        finish(end, false);
    }
    advance(now);
}

PullRefreshResult PullRefreshController::drag(float dy, double now) {
    auto sample = applyPullDelta(stroke_.requested, dy, viewport_);
    if (stroke_.inferred && dy > 0) {
        // Unphased touchpad packets have no finger-up signal. Bound the
        // travel smoothly while keeping each small outward packet visible.
        constexpr float range = 124;
        const float gap = std::max(0.f, range - stroke_.requested);
        sample.offset = stroke_.requested - gap * std::expm1(-.55f * dy / range);
    }
    stroke_.requested = sample.offset;
    if (stroke_.discrete && !reduce_) travel_ = {now, height_, wheelSpeed_};
    else height_ = sample.offset;
    if (sample.residualDownScrollDY < 0 || (motion_ == Motion::working && sample.offset == 0)) {
        stroke_.target = Target::document;
        stroke_.mayReload = false;
        if (motion_ == Motion::working) {
            scrollThrough_ = sample.residualDownScrollDY < 0;
            transition(Motion::closing, now);
            if (!scrollThrough_) return {Action::consume};
        } else {
            transition(stroke_.discrete && height_ > 0 ? Motion::returning : Motion::idle, now);
        }
        return {Action::forwardResidual, sample.residualDownScrollDY, true};
    }
    if (stroke_.mayReload && !stroke_.discrete && !stroke_.inferred && !stroke_.expires &&
        height_ >= triggerOffsetY && motion_ == Motion::following) beginLoad(now);
    return {Action::consume};
}

PullRefreshResult PullRefreshController::detent(const lg::InputEvent& event,
                                                 const PullRefreshMetrics& metrics, double now) {
    if (!event.dy || !vertical(event)) return {};
    if (metrics.canInnerScrollUp || stroke_.target == Target::nested) {
        cancelPendingPull(now);
        stroke_.target = Target::nested;
        stroke_.expires = now + wheelPause;
        return {};
    }
    if (!available(metrics) || (stroke_.target == Target::document && event.precise)) {
        cancelPendingPull(now);
        stroke_.target = Target::document;
        stroke_.expires = now + wheelPause;
        return {};
    }
    if (!isOwningGesture()) {
        if (event.dy < 0 || motion_ == Motion::working) return {};
        stroke_ = {};
        stroke_.target = Target::refresh;
        stroke_.discrete = !event.precise;
        previewHeight_ = wheelSpeed_ = 0;
        stroke_.mayReload = showIndicator_ = true;
        stroke_.requested = height_;
        transition(Motion::following, now);
    }
    stroke_.expires = now + wheelPause;
    const float dy = event.precise ? event.dy :
        event.dy > 0 ? 128.f * std::min(event.dy, 1.f) : event.dy * 40.f;
    auto r = drag(dy, now);
    if (!event.precise && r.kind == Action::forwardResidual) r.deltaY /= 40.f;
    return r;
}

PullRefreshResult PullRefreshController::inertial(Phase phase, float dy,
                                                   const PullRefreshMetrics& m, double now) {
    if (isOwningGesture() && !stroke_.expires) finish(now, true);
    if (phase == Phase::MomentumEnded) {
        const bool consumed = skipMomentum_;
        skipMomentum_ = false;
        return {consumed ? Action::consume : Action::passThrough};
    }
    if (skipMomentum_) {
        if (dy > 0 && motion_ == Motion::returning && !travel_.velocity &&
            phase == Phase::MomentumBegan && !reduce_) {
            // Carry the release speed once. Arming progress stays tied to
            // the finger's final position, independent of the fling tail.
            const float launch = std::min(3600.f, dy * 35);
            travel_ = {now, height_, launch};
        }
        // A change of sign in the tail is still part of the same fling.
        // Chromium has no open gesture to receive it after a pull.
        return {Action::consume};
    }
    // A native child owns the complete fling, even when a delayed position
    // update reports the top partway through it. Never arm on inertia.
    if (m.nativeElasticity || dy <= 0 || !available(m) || stroke_.target == Target::nested) return {};
    const double interval = std::clamp(now - lastInput_, 1. / 120, 1. / 30);
    skipMomentum_ = true;
    showIndicator_ = false;
    transition(Motion::returning, now - 1. / 120, std::min(6000.f, float(.4 * dy / interval)));
    advance(now);
    return {Action::endChromiumMomentumAtTop};
}

PullRefreshResult PullRefreshController::input(const lg::InputEvent& event,
                                              const PullRefreshMetrics& metrics, double now) {
    const auto phase = event.phase;
    const bool touchingReturn = motion_ == Motion::returning &&
        (phase == Phase::Began || phase == Phase::MayBegin);
    // Catch the preview actually displayed on the previous frame. Inertia
    // can stretch the gap much farther than the visible progress.
    if (touchingReturn) previewHeight_ = displayState().progress * triggerOffsetY;
    else if (motion_ != Motion::closing) step(now);
    clock_ = now;
    const float dy = event.dy;
    reduce_ = metrics.reducedMotion;
    viewport_ = metrics.viewportHeight;
    lastY_ = metrics.scrollY.value_or(lastY_);
    if (phase == Phase::MomentumBegan || phase == Phase::MomentumChanged || phase == Phase::MomentumEnded) {
        auto result = inertial(phase, dy, metrics, now);
        lastInput_ = now;
        return result;
    }
    if (phase == Phase::Ended || phase == Phase::Cancelled) {
        const bool ours = isOwningGesture();
        finish(now, phase == Phase::Cancelled);
        return {ours ? Action::consume : Action::passThrough};
    }
    if (phase == Phase::MayBegin || phase == Phase::Began) {
        const bool preliminary = phase == Phase::MayBegin;
        const bool catching = stroke_.target == Target::refresh && motion_ == Motion::following &&
                              !stroke_.mayReload && !stroke_.expires;
        if (stroke_.expires && motion_ == Motion::following) transition(Motion::idle, now);
        const bool hadBegin = !preliminary && stroke_.sentBegin;
        stroke_ = {};
        stroke_.sentBegin = hadBegin;
        stroke_.offered = available(metrics);
        stroke_.assisted = metrics.smoothedWheel;
        stroke_.inferred = event.inferredWheelPhase;
        if (!preliminary) skipMomentum_ = false;
        if (metrics.canInnerScrollUp) stroke_.target = Target::nested;
        else if (stroke_.offered && (motion_ == Motion::returning || catching)) {
            if (stroke_.assisted) transition(Motion::idle, now);
            else {
                transition(Motion::following, now);
                stroke_.target = Target::refresh;
                stroke_.requested = height_;
                if (preliminary) return {Action::consume};
            }
        }
        if (preliminary) {
            stroke_.sentBegin = true;
            return {};
        }
    }
    if (stroke_.target == Target::unwind) return {Action::consume};
    if (motion_ == Motion::working || motion_ == Motion::closing) {
        // Re-grabbing the gap at the top stretches the same pull. A new
        // downward scroll, horizontal gesture or nested scroller still
        // gets the first delta without waiting for the animation.
        const bool catchGap = !scrollThrough_ && stroke_.target == Target::undecided &&
            dy > 0 && vertical(event) && metrics.atTop && !metrics.canInnerScrollUp && lastY_ <= 1;
        if (catchGap) {
            stroke_.target = Target::refresh;
            stroke_.requested = height_;
            if (motion_ == Motion::closing) {
                load_ = Load::completed;
                transition(Motion::working, now);
            }
        }
        if (stroke_.target == Target::refresh) {
            if (phase == Phase::Unspecified) return detent(event, metrics, now);
            auto result = drag(dy, now);
            if (catchGap && stroke_.sentBegin) return {Action::cancelChromiumGesture};
            return result;
        }
        if (!dy && !event.dx) return {scrollThrough_ ? Action::passThrough : Action::consume};
        stroke_.target = Target::document;
        stroke_.offered = false;
        if (phase == Phase::Unspecified) stroke_.expires = now + wheelPause;
        scrollThrough_ = true;
        skipMomentum_ = false;
        if (motion_ == Motion::working) transition(Motion::closing, now);
        return {};
    }
    if (phase == Phase::Unspecified) return detent(event, metrics, now);
    if (!event.precise || !metrics.reloadable) return {};
    lastInput_ = now;
    if (stroke_.target == Target::nested) return {};
    if (metrics.canInnerScrollUp || lastY_ > 1) {
        const bool handoff = isOwningGesture();
        if (handoff) transition(Motion::idle, now);
        stroke_.target = metrics.canInnerScrollUp ? Target::nested : Target::document;
        return handoff ? ScrollResult{Action::forwardResidual, dy, true} : ScrollResult{};
    }
    if (stroke_.target == Target::refresh) return drag(dy, now);
    if (!dy && !event.dx) {
        stroke_.sentBegin = true;
        return {};
    }
    const bool fromPage = stroke_.target == Target::document;
    const bool fresh = !fromPage && stroke_.offered;
    if (dy <= 0 || !vertical(event) || !available(metrics) ||
        (!fresh && (metrics.nativeElasticity || event.inferredWheelPhase))) {
        stroke_.target = Target::document;
        return {};
    }
    stroke_.target = Target::refresh;
    stroke_.mayReload = showIndicator_ = fresh;
    previewHeight_ = 0;
    stroke_.requested = height_;
    transition(Motion::following, now);
    drag(dy, now);
    if (!fresh) return {Action::cancelChromiumGestureAtTop, 0, false, true};
    return {stroke_.sentBegin ? Action::cancelChromiumGesture : Action::consume};
}

PullRefreshDisplayState PullRefreshController::displayState() const {
    DisplayState state{};
    if (!showIndicator_ || !isActive()) return state;
    const bool spinning = motion_ == Motion::working || motion_ == Motion::closing;
    state.kind = spinning ? Mark::spinning : Mark::pulling;
    const float preview = motion_ == Motion::returning && !assistedReturn_
        ? std::min(previewHeight_, recoilOffset(travel_.from, 0, 0, clock_ - previewStart_)) : height_;
    const float limit = motion_ == Motion::following && !stroke_.mayReload ? previewHeight_ : triggerOffsetY;
    state.progress = spinning ? 1.f : unit(std::min(preview, limit) / triggerOffsetY);
    state.opacity = spinning ? unit(height_ / holdOffsetY) : state.progress;
    state.shiftUp = spinning ? std::max(0.f, centerOffsetBelowToolbar - height_ * .5f) : 0;
    if (spinning) {
        state.spinElapsed = float(std::max(0., clock_ - workBegan_));
        if (!reduce_) {
            state.popScale = popScale(state.spinElapsed);
            state.rotationRadians = spinAngleRadians(state.spinElapsed);
        }
    }
    return state;
}

lg::Vec4 PullRefreshController::canvasColor(lg::Vec4 background) {
    // The exposed canvas belongs to this pull. A navigation or a scroll
    // handoff can replace the document before the gap has closed.
    if (!isActive()) return background;
    if (!canvas_.w) canvas_ = background;
    return canvas_;
}

void PullRefreshController::draw(const lg::ElementContext& ctx, lg::DrawList& out,
                                  lg::Rect gap, lg::Vec4 color, bool fillGap) const {
    if (!isActive() || gap.w <= 0 || gap.h <= 0) return;
    gap.h = std::min(gap.h, height_);
    color.w = 1;
    if (fillGap) out.backdropRects.push_back(lg::makeRectCmd(ctx, gap, 0, color));
    const auto mark = displayState();
    if (mark.opacity <= 0 || mark.kind == Mark::hidden) return;
    const bool dark = color.x * .2126f + color.y * .7152f + color.z * .0722f < .55f;
    const float size = mark.kind == Mark::spinning ? std::min(.98f * gap.h, spinnerSize * mark.popScale) : spinnerSize;
    const float y = gap.y + centerOffsetBelowToolbar - mark.shiftUp;
    // A fling can stretch the canvas beyond the finger's last position.
    // A preview already hidden on reversal must remain hidden in that tail.
    if (mark.kind == Mark::pulling)
        gap.h = std::min(gap.h, mark.progress * triggerOffsetY);
    if (y - size * .5f >= gap.bottom()) return;
    lg::ImageStyle style;
    style.layer = lg::ImageLayer::Backdrop;
    style.scale = lg::ImageScale::Stretch;
    style.clipRect = {gap.x, gap.y, gap.w, gap.h};
    style.opacity = mark.kind == Mark::spinning ? mark.opacity : 1.f;
    out.drawImage(indicator(mark, dark), {gap.center().x - size / 2, y - size / 2, size, size}, style);
}
} // namespace safarium
