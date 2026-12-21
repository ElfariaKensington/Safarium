#include "elastic_scroll.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace safarium {
using lg::ScrollPhase;
namespace {
constexpr float kMaxVelocity = 12000, kMinImpact = 80, kOmega = 15;
constexpr double kFrameTime = 1.0 / 120.0;
constexpr double kEdgeHold = .085, kMaxEdgeHold = .450;
float signOf(float value) { return value < 0 ? -1.f : 1.f; }
bool opposing(float a, float b) { return (a < 0 && b > 0) || (a > 0 && b < 0); }
float singleTapPeak(float step) {
    const float v0 = step * 3.2f;
    const float denom = kOmega * step - v0;
    return std::min(kMaxVelocity, denom > .001f ? std::max(v0, denom * std::exp(v0 / denom - 1)) : v0);
}
}
float PageScrollMetrics::maxScrollY() const { return std::max(0.f, contentHeight - viewportHeight); }
bool PageScrollMetrics::isVerticallyScrollable() const { return maxScrollY() > .5f; }
bool PageScrollMetrics::isAtTopEdge(float tolerance) const { return scrollY <= tolerance && !canInnerScrollUp; }
bool PageScrollMetrics::isAtBottomEdge(float tolerance) const { return scrollY >= maxScrollY() - tolerance && !canInnerScrollDown; }

float ElasticScrollEngine::hyperbolicElasticDelta(float force, float viewport, float coefficient) {
    if (force == 0 || viewport <= 0 || coefficient <= 0) return 0;
    const float magnitude = std::abs(force);
    return signOf(force) * ((coefficient * magnitude * viewport) / (viewport + coefficient * magnitude));
}
float ElasticScrollEngine::hyperbolicReboundDelta(float stretch, float viewport, float coefficient) {
    if (stretch == 0 || viewport <= 0 || coefficient <= 0) return 0;
    const float clamped = std::min(std::abs(stretch), std::max(0.f, viewport - 1));
    return signOf(stretch) * ((clamped * viewport) / (coefficient * std::max(1.f, viewport - clamped)));
}
float ElasticScrollEngine::elasticDelta(float initialPosition, float initialVelocity, double elapsedTime) {
    const double t = std::max(0., elapsedTime);
    return float((initialPosition - .27 * initialVelocity * t) * std::exp(-12.5 * t));
}
bool ElasticScrollEngine::isOverscrolling() const { return std::abs(stretch_) > .01f; }
bool ElasticScrollEngine::isElasticInteractionActive() const { return isOverscrolling() || animation_ || keyboard_; }
float ElasticScrollEngine::viewportLength() const { return metrics_.viewportHeight > 1 ? std::max(320.f, metrics_.viewportHeight) : 800.f; }
float ElasticScrollEngine::clampScroll(float value) const { return std::clamp(value, 0.f, metrics_.maxScrollY()); }
float ElasticScrollEngine::clampStretch(float value) const {
    const float limit = viewportLength() * .45f;
    return std::clamp(value, -limit, limit);
}
float ElasticScrollEngine::edgeTolerance() const { return std::max(.5f, metrics_.pageScale * metrics_.pageZoomFactor * .75f); }
bool ElasticScrollEngine::canStretch(float dy) const {
    if (dy < 0) return !metrics_.canInnerScrollUp && !innerUp_;
    if (dy > 0) return !metrics_.canInnerScrollDown && !innerDown_;
    return false;
}
bool ElasticScrollEngine::rendererAtEdge(float sign) const {
    return sign < 0 ? metrics_.scrollY <= edgeTolerance() : metrics_.scrollY >= metrics_.maxScrollY() - edgeTolerance();
}
bool ElasticScrollEngine::attachedToEdge() const {
    const float tolerance = std::max(1.f, metrics_.pageScale * metrics_.pageZoomFactor * 1.25f);
    if (stretch_ < -.0001f) return estimated_ <= tolerance;
    if (stretch_ > .0001f) return estimated_ >= metrics_.maxScrollY() - tolerance;
    return false;
}
void ElasticScrollEngine::noteDirection(float sign, double now) {
    if (activeSign_ != sign) { activeSign_ = sign; lastTelemetryProgress_ = now; }
}
void ElasticScrollEngine::setStretch(float value) { stretch_ = std::isfinite(value) ? value : 0; }

void ElasticScrollEngine::resetImmediately() {
    cancelKeyboard(true);
    animation_.reset();
    direct_ = momentum_ = directOwnsStretch_ = false;
    gestureForwarded_ = mayBeginForwarded_ = momentumForwarded_ = false;
    innerUp_ = innerDown_ = false;
    activeSign_ = ignoredSign_ = stalledSign_ = sameDirectionAccum_ = 0;
    axisX_ = axisY_ = 0;
    axisTime_ = 0;
    samples_.clear();
    force_ = 0;
    setStretch(0);
}

void ElasticScrollEngine::updateMetrics(PageScrollMetrics input, bool resync, double now) {
    // The layout viewport is scaled only by browser zoom, whereas document
    // and scroll positions additionally include visual-viewport pinch scale.
    const float zoom = std::max(.25f, input.pageZoomFactor), scale = std::max(1.f, input.pageScale);
    const bool scaleChanged = std::abs(scale - metrics_.pageScale) > .001f || std::abs(zoom - metrics_.pageZoomFactor) > .001f;
    input.viewportHeight = std::max(0.f, input.viewportHeight * zoom);
    input.contentHeight = std::max(input.viewportHeight, input.contentHeight * zoom * scale);
    input.scrollY = std::clamp(input.scrollY * zoom * scale, 0.f, input.maxScrollY());
    input.pageZoomFactor = zoom;
    input.pageScale = scale;
    const float previous = lastTelemetryY_;
    if ((activeSign_ < 0 && input.scrollY < previous - .5f) || (activeSign_ > 0 && input.scrollY > previous + .5f))
        lastTelemetryProgress_ = now;
    lastTelemetryY_ = input.scrollY;
    metrics_ = input;
    if (resync && animation_ && animation_->edgeDeadline) {
        const float sign = signOf(animation_->velocity);
        if (rendererAtEdge(sign)) { ignoredSign_ = sign; momentum_ = false; }
        else if ((sign < 0 && input.scrollY < previous - .5f) || (sign > 0 && input.scrollY > previous + .5f))
            animation_->edgeDeadline = std::min(animation_->edgeMaxDeadline, now + kEdgeHold);
    }
    if (resync || (scaleChanged && !isOverscrolling() && !animation_)) {
        if (keyboard_ && !keyboard_->startPage) {
            keyboard_->liveTelemetry = true;
            const bool top = keyboard_->sign < 0 && input.isAtTopEdge();
            const bool bottom = keyboard_->sign > 0 && input.maxScrollY() > .5f && input.isAtBottomEdge();
            if (top || bottom) {
                auto glide = *keyboard_;
                keyboard_.reset();
                if (glide.emittedBegan && onSyntheticScroll) onSyntheticScroll(0, ScrollPhase::Ended);
                estimated_ = top ? 0 : input.maxScrollY();
                spaceLatchedSign_ = glide.sign; spaceChain_ = 0;
                const float impact = std::max(std::abs(glide.velocity), std::min(2200.f, glide.peak * .34f));
                if (impact >= kMinImpact) startBounce(glide.sign * impact, 0, now);
            } else {
                const float lead = std::max(48.f, std::abs(keyboard_->velocity) * .018f);
                estimated_ = keyboard_->sign < 0 ? std::clamp(estimated_, input.scrollY - lead, input.scrollY)
                    : std::clamp(estimated_, input.scrollY, input.scrollY + lead);
                estimated_ = clampScroll(estimated_);
            }
        } else if (!keyboard_) {
            if (!input.synchronousPosition && (direct_ || momentum_) && activeSign_ &&
                !isOverscrolling() && !animation_ && !scaleChanged) {
                const float threshold = momentum_ ? .5f : 24.f;
                const bool stale = (activeSign_ < 0 && input.scrollY > estimated_ + threshold) ||
                                   (activeSign_ > 0 && input.scrollY < estimated_ - threshold);
                if (!(stale && now - lastTelemetryProgress_ < .180)) estimated_ = input.scrollY;
            } else estimated_ = input.scrollY;
        }
    }
    estimated_ = clampScroll(estimated_);
    if ((spaceLatchedSign_ < 0 && (estimated_ > 1 || input.canInnerScrollUp)) ||
        (spaceLatchedSign_ > 0 && (estimated_ < input.maxScrollY() - 1 || input.canInnerScrollDown))) spaceLatchedSign_ = 0;
}

void ElasticScrollEngine::startBounce(float velocity, float initial, double now, bool awaitRenderer) {
    const float v = std::clamp(velocity, -kMaxVelocity, kMaxVelocity);
    if (std::abs(initial) <= .01f && std::abs(v) < kMinImpact) {
        animation_.reset(); force_ = 0; setStretch(0); return;
    }
    const bool wasAnimating = animation_.has_value();
    Animation animation;
    animation.startTime = now;
    animation.initialStretch = initial;
    animation.velocity = v;
    if (awaitRenderer && std::abs(initial) < .01f && !rendererAtEdge(signOf(v))) {
        animation.edgeDeadline = now + kEdgeHold;
        animation.edgeMaxDeadline = now + kMaxEdgeHold;
    }
    // Keep a release from an existing stretch continuous. A fresh impact
    // needs a visible first sample, but its clock must use that same sample
    // as the starting point so the next display frame never runs backward.
    if (!keyboard_ && !animation.edgeDeadline && !wasAnimating && std::abs(initial) <= .01f)
        animation.startTime -= kFrameTime;
    animation_ = animation;
    advanceRubberBand(now);
}
void ElasticScrollEngine::recoil(double now) {
    const bool already = animation_ && ((stretch_ < 0 && animation_->velocity >= 0) || (stretch_ > 0 && animation_->velocity <= 0));
    if (!already && std::abs(stretch_) > .01f) startBounce(0, stretch_, now);
}
void ElasticScrollEngine::advanceRubberBand(double now) {
    if (!animation_) return;
    if (animation_->edgeDeadline) {
        const float sign = signOf(animation_->velocity);
        if (rendererAtEdge(sign)) ++animation_->edgeReportedTicks;
        if (animation_->edgeReportedTicks > 1) {
            if (std::abs(animation_->velocity) < kMinImpact) { animation_.reset(); return; }
            animation_->edgeDeadline.reset();
            animation_->startTime = now - kFrameTime;
            ignoredSign_ = sign;
            momentum_ = false;
        } else if (now >= *animation_->edgeDeadline) {
            stalledSign_ = sign;
            animation_.reset();
            return;
        } else return;
    }
    const double elapsed = std::max(0., now - animation_->startTime);
    const float next = elasticDelta(animation_->initialStretch, -animation_->velocity, elapsed);
    if (elapsed > .024 && std::abs(next) < .22f) {
        animation_.reset();
        force_ = 0;
        setStretch(0);
    } else setStretch(next);
}
void ElasticScrollEngine::recordVelocity(float delta, double now) {
    if (!samples_.empty()) {
        double gap = now - samples_.back().time;
        if (gap >= .100 || gap < -.001) samples_.clear();
    }
    samples_.push_back({now, delta});
    while (samples_.size() > 2 && samples_.front().time < now - .040) samples_.erase(samples_.begin());
}
float ElasticScrollEngine::velocity(float fallback) const {
    if (samples_.size() >= 2) {
        const auto span = samples_.back().time - samples_.front().time;
        if (span > 0) {
            float sum = 0;
            for (size_t i = 1; i < samples_.size(); ++i) sum += samples_[i].delta;
            return float(sum / std::max(span, kFrameTime * (samples_.size() - 1)));
        }
    }
    return float(fallback / kFrameTime);
}
bool ElasticScrollEngine::predominantVertical(float dx, float dy, double now) {
    if (axisTime_ > 0) {
        const float decay = float(std::exp(-std::max(0., now - axisTime_) / .120));
        axisX_ *= decay; axisY_ *= decay;
    }
    axisTime_ = now;
    axisX_ += std::abs(dx); axisY_ += std::abs(dy);
    return axisY_ >= axisX_;
}
void ElasticScrollEngine::markDirectForward(ScrollPhase phase, ElasticScrollResult& result) {
    if (gestureForwarded_) return;
    gestureForwarded_ = true;
    mayBeginForwarded_ = false;
    if (phase == ScrollPhase::Changed) result.synthesizeBegan = true;
}
void ElasticScrollEngine::markMomentumForward(ScrollPhase phase, ElasticScrollResult& result) {
    if (momentumForwarded_) return;
    momentumForwarded_ = true;
    if (phase == ScrollPhase::MomentumChanged) result.synthesizeMomentumBegan = true;
}

ElasticScrollResult ElasticScrollEngine::handle(const lg::InputEvent& event, double now) {
    ElasticScrollResult result;
    if (event.type != lg::InputEvent::Scroll) return result;
    result.handled = true;
    if (reducedMotion) {
        if (isElasticInteractionActive()) resetImmediately();
        if (event.precise || event.phase != ScrollPhase::Unspecified) estimated_ = clampScroll(estimated_ - event.dy);
        return result;
    }
    switch (event.phase) {
    case ScrollPhase::MomentumBegan: case ScrollPhase::MomentumChanged: case ScrollPhase::MomentumEnded:
        result.consumed = momentumEvent(event.phase, -event.dx, -event.dy, now, result); break;
    case ScrollPhase::MayBegin: case ScrollPhase::Began: case ScrollPhase::Changed: case ScrollPhase::Ended: case ScrollPhase::Cancelled:
        result.consumed = directEvent(event.phase, -event.dx, -event.dy, now, result); break;
    case ScrollPhase::Unspecified:
        cancelKeyboard(true);
        if (opposing(stretch_, -event.dy)) recoil(now);
        if (canStretch(-event.dy) || (!isOverscrolling() && !animation_)) estimated_ = clampScroll(estimated_ - event.dy);
        break;
    }
    return result;
}

bool ElasticScrollEngine::directEvent(ScrollPhase phase, float dx, float dy, double now, ElasticScrollResult& result) {
    const bool begins = phase == ScrollPhase::MayBegin || phase == ScrollPhase::Began;
    if (begins || phase == ScrollPhase::Changed) cancelKeyboard(true);
    if (begins && animation_ && animation_->edgeDeadline) animation_.reset();
    if (begins) {
        if (!isOverscrolling() && !animation_ && !momentum_) estimated_ = metrics_.scrollY;
        momentum_ = false; activeSign_ = ignoredSign_ = stalledSign_ = 0;
        momentumForwarded_ = directOwnsStretch_ = false;
        sameDirectionAccum_ = 0;
        samples_.clear(); axisX_ = axisY_ = 0; axisTime_ = 0;
        innerUp_ = metrics_.canInnerScrollUp; innerDown_ = metrics_.canInnerScrollDown;
        if (animation_ && attachedToEdge()) {
            animation_.reset();
            force_ = hyperbolicReboundDelta(stretch_, viewportLength());
        }
        if (phase == ScrollPhase::MayBegin) {
            gestureForwarded_ = mayBeginForwarded_ = true;
            return false;
        }
        direct_ = true;
        gestureForwarded_ = false;
        if (dx == 0 && dy == 0) {
            gestureForwarded_ = true; mayBeginForwarded_ = false; return false;
        }
    }
    if (phase == ScrollPhase::Ended || phase == ScrollPhase::Cancelled) {
        direct_ = false; activeSign_ = 0; directOwnsStretch_ = false; sameDirectionAccum_ = 0;
        const bool forwardEnd = gestureForwarded_;
        gestureForwarded_ = false;
        axisX_ = axisY_ = 0; axisTime_ = 0;
        if (std::abs(stretch_) > .01f) recoil(now);
        else { setStretch(0); force_ = 0; }
        const bool consumed = !forwardEnd && (isOverscrolling() || animation_);
        result.closeOrphanedMayBegin = consumed && mayBeginForwarded_;
        mayBeginForwarded_ = false;
        return consumed;
    }
    direct_ = true;
    const bool attached = attachedToEdge();
    const bool opposes = attached && opposing(stretch_, dy);
    const bool canOppose = metrics_.isVerticallyScrollable() || !canStretch(dy);
    const bool tremor = !opposes && !directOwnsStretch_ && sameDirectionAccum_ + std::abs(dy) < 4 && std::abs(stretch_) > 1;
    if (attached && animation_ && (!opposes || directOwnsStretch_ || !canOppose) && !tremor) {
        animation_.reset(); force_ = hyperbolicReboundDelta(stretch_, viewportLength());
    }
    recordVelocity(dy, now);
    if (!predominantVertical(dx, dy, now) || (dy == 0 && dx != 0 && !directOwnsStretch_)) {
        if (attached && isOverscrolling() && !directOwnsStretch_) recoil(now);
        markDirectForward(phase, result);
        return false;
    }
    if (dy == 0) return !gestureForwarded_ && attached && isOverscrolling();
    const float previous = estimated_;
    const bool grab = metrics_.synchronousPosition && !directOwnsStretch_ && stretch_ != 0 && canStretch(dy);
    if (grab) {
        // Opposite momentum can move the bounded position while the old
        // spring is still decaying. Grab the position actually on screen.
        const float visible = previous + stretch_;
        animation_.reset();
        estimated_ = clampScroll(visible);
        setStretch(visible - estimated_);
        force_ = hyperbolicReboundDelta(stretch_, viewportLength());
        directOwnsStretch_ = stretch_ != 0;
        sameDirectionAccum_ = 0;
    }
    bool consumed = applyDirect(dy, now, result);
    if (grab) {
        // The ScrollView still starts at the pre-grab bounded position.
        consumed = estimated_ == previous;
        result.residualDeltaY = previous - estimated_;
    }
    if (!consumed) markDirectForward(phase, result);
    return consumed;
}

bool ElasticScrollEngine::applyDirect(float dy, double now, ElasticScrollResult& result) {
    const float viewport = viewportLength();
    if (std::abs(stretch_) > .0001f && attachedToEdge()) {
        if (opposing(stretch_, dy)) {
            if (!directOwnsStretch_ && (metrics_.isVerticallyScrollable() || !canStretch(dy))) {
                recoil(now);
                if (canStretch(dy)) estimated_ = clampScroll(estimated_ + dy);
                return false;
            }
            if (!directOwnsStretch_) {
                animation_.reset(); directOwnsStretch_ = true; sameDirectionAccum_ = 0;
            }
            const float remainder = stretch_ + dy;
            if (opposing(stretch_, remainder) || remainder == 0) {
                directOwnsStretch_ = false; sameDirectionAccum_ = 0; force_ = 0; setStretch(0);
                if (!metrics_.isVerticallyScrollable() && canStretch(remainder)) {
                    directOwnsStretch_ = true;
                    force_ = remainder;
                    setStretch(clampStretch(hyperbolicElasticDelta(force_, viewport)));
                    return true;
                }
                if (std::abs(remainder) <= .001f) return true;
                if (metrics_.synchronousPosition)
                    return applyBoundedDelta(remainder, now, result);
                result.residualDeltaY = -remainder;
                estimated_ = clampScroll(estimated_ + remainder);
                return false;
            }
            force_ = hyperbolicReboundDelta(remainder, viewport);
            setStretch(remainder);
            return true;
        }
        if (!directOwnsStretch_) {
            sameDirectionAccum_ += std::abs(dy);
            if (sameDirectionAccum_ < 4 && std::abs(stretch_) > 1) return true;
            animation_.reset(); force_ = hyperbolicReboundDelta(stretch_, viewport);
        }
        directOwnsStretch_ = true;
        force_ += dy;
        setStretch(clampStretch(hyperbolicElasticDelta(force_, viewport)));
        return true;
    }
    return applyBoundedDelta(dy, now, result);
}

bool ElasticScrollEngine::applyBoundedDelta(float dy, double now, ElasticScrollResult& result) {
    if (!canStretch(dy)) return false;
    const float viewport = viewportLength();
    const float edge = dy < 0 ? 0 : metrics_.maxScrollY();
    if (std::abs(estimated_ - edge) <= (metrics_.synchronousPosition ? 0.f : edgeTolerance())) {
        estimated_ = edge; directOwnsStretch_ = true; force_ = dy;
        setStretch(clampStretch(hyperbolicElasticDelta(force_, viewport)));
        return true;
    }
    if ((dy < 0 && estimated_ + dy < edge) || (dy > 0 && estimated_ + dy > edge)) {
        const float toEdge = edge - estimated_;
        estimated_ = edge;
        result.residualDeltaY = -toEdge;
        directOwnsStretch_ = true; force_ = dy - toEdge;
        setStretch(clampStretch(hyperbolicElasticDelta(force_, viewport)));
        return false;
    }
    estimated_ = clampScroll(estimated_ + dy);
    noteDirection(signOf(dy), now);
    return false;
}

bool ElasticScrollEngine::momentumEvent(ScrollPhase phase, float dx, float dy, double now, ElasticScrollResult& result) {
    if (phase == ScrollPhase::MomentumEnded) {
        const bool locked = ignoredSign_ != 0;
        momentum_ = false; activeSign_ = ignoredSign_ = stalledSign_ = 0;
        const bool forwarded = momentumForwarded_;
        momentumForwarded_ = false; samples_.clear();
        if (std::abs(stretch_) > .01f && !animation_) startBounce(0, stretch_, now);
        return !forwarded && (locked || isOverscrolling() || animation_);
    }
    if (ignoredSign_) {
        const bool same = (ignoredSign_ < 0 && dy <= .5f) || (ignoredSign_ > 0 && dy >= -.5f);
        if (same) {
            if (std::abs(dx) > std::abs(dy) && std::abs(dx) > .5f) { markMomentumForward(phase, result); return false; }
            return true;
        }
        ignoredSign_ = 0; samples_.clear();
        if ((metrics_.isVerticallyScrollable() || !canStretch(dy)) && !momentumForwarded_) {
            momentumForwarded_ = true; result.synthesizeMomentumBegan = true;
        }
    }
    if (phase == ScrollPhase::MomentumBegan) { momentumForwarded_ = false; stalledSign_ = 0; }
    momentum_ = true;
    if (metrics_.synchronousPosition && !samples_.empty() && opposing(samples_.back().delta, dy))
        samples_.clear();
    recordVelocity(dy, now);
    const float v = velocity(dy);
    if (dy == 0) {
        if (dx != 0) { markMomentumForward(phase, result); return false; }
        return !momentumForwarded_ && (isOverscrolling() || animation_);
    }
    const float sign = signOf(dy);
    const float edge = sign < 0 ? 0 : metrics_.maxScrollY();
    const bool crosses = sign < 0 ? estimated_ + dy < edge : estimated_ + dy > edge;
    const bool reachesEdge = crosses || (metrics_.synchronousPosition && estimated_ + dy == edge);
    // A reversed fling can reach the far edge before the original recoil
    // finishes. Let the impact below take ownership in this same event.
    if (metrics_.synchronousPosition && metrics_.isVerticallyScrollable() &&
        opposing(stretch_, dy) && canStretch(dy) && reachesEdge) {
        animation_.reset();
        force_ = 0;
        setStretch(0);
    }
    if (std::abs(stretch_) > .01f && attachedToEdge()) {
        if (opposing(stretch_, dy)) {
            if (!metrics_.isVerticallyScrollable() && canStretch(dy)) {
                ignoredSign_ = signOf(dy); momentum_ = false;
                if (std::abs(v) >= kMinImpact) startBounce(v, stretch_, now); else recoil(now);
                return true;
            }
            recoil(now);
            if (canStretch(dy)) estimated_ = clampScroll(estimated_ + dy);
            markMomentumForward(phase, result);
            return false;
        }
        ignoredSign_ = signOf(stretch_); momentum_ = false;
        bool keep = false;
        if (animation_ && !opposing(animation_->velocity, v)) {
            const auto elapsed = std::max(0., now - animation_->startTime);
            keep = std::abs(elasticDelta(animation_->initialStretch, -animation_->velocity, elapsed + .05)) >=
                   std::abs(elasticDelta(stretch_, -v, .05));
        }
        if (!keep) startBounce(v, stretch_, now);
        return true;
    }
    if (animation_ && animation_->edgeDeadline) {
        const float heldSign = signOf(animation_->velocity);
        if (sign != heldSign) animation_.reset();
        else if (rendererAtEdge(heldSign)) { ignoredSign_ = heldSign; momentum_ = false; return true; }
        else {
            animation_->velocity = std::clamp(v, -kMaxVelocity, kMaxVelocity);
            estimated_ = clampScroll(estimated_ + dy);
            noteDirection(heldSign, now);
            markMomentumForward(phase, result);
            return false;
        }
    }
    if (!canStretch(dy)) { markMomentumForward(phase, result); return false; }
    if (stalledSign_) {
        if (stalledSign_ == sign) {
            estimated_ = clampScroll(estimated_ + dy); noteDirection(sign, now); markMomentumForward(phase, result); return false;
        }
        stalledSign_ = 0;
    }
    const bool atEstimate = std::abs(estimated_ - edge) <= edgeTolerance();
    if (atEstimate || reachesEdge) {
        // Native content applies the residual synchronously below, so it
        // does not need Chromium's two-telemetry-frame edge hold.
        const bool atRenderer = metrics_.synchronousPosition || rendererAtEdge(sign);
        const float toEdge = edge - estimated_;
        estimated_ = edge;
        if (atRenderer) {
            ignoredSign_ = sign; momentum_ = false;
            if (!atEstimate || (metrics_.synchronousPosition && std::abs(toEdge) > .0001f))
                result.residualDeltaY = -toEdge;
        } else noteDirection(sign, now);
        if (!atRenderer || !atEstimate || result.residualDeltaY) markMomentumForward(phase, result);
        if (std::abs(v) >= kMinImpact) {
            const bool keep = animation_ && signOf(animation_->velocity) == sign && std::abs(animation_->velocity) >= std::abs(v);
            if (!keep) startBounce(v, 0, now, !atRenderer);
        }
        return atEstimate && atRenderer && !result.residualDeltaY;
    }
    estimated_ = clampScroll(estimated_ + dy);
    noteDirection(sign, now);
    markMomentumForward(phase, result);
    return false;
}

float ElasticScrollEngine::pageStepDistance(bool startPage) const {
    const float visible = std::max(1.f, viewportLength() - (startPage ? 0.f : std::max(0.f, obscuredTopInset)));
    return std::max(1.f, std::max(visible * .875f, visible - 40.f));
}
void ElasticScrollEngine::cancelKeyboard(bool emitEnded) {
    spaceChain_ = lastSpaceSign_ = spaceLatchedSign_ = 0; lastSpaceTime_ = 0;
    if (!keyboard_) return;
    const bool began = keyboard_->emittedBegan;
    keyboard_.reset();
    if (emitEnded && began && onSyntheticScroll) onSyntheticScroll(0, ScrollPhase::Ended);
}
void ElasticScrollEngine::triggerSpaceScroll(int direction, bool repeat, bool startPage, bool line, double now) {
    if (!direction) return;
    const float sign = direction < 0 ? 1.f : -1.f;
    const float step = line ? 56.f : pageStepDistance(startPage);
    if (reducedMotion) {
        cancelKeyboard(true);
        if (onSyntheticScroll) {
            onSyntheticScroll(0, ScrollPhase::Began); onSyntheticScroll(-sign * step, ScrollPhase::Changed); onSyntheticScroll(0, ScrollPhase::Ended);
        }
        if (!startPage) estimated_ = clampScroll(estimated_ + sign * step);
        return;
    }
    const bool top = !startPage && sign < 0 && estimated_ <= .5f && !metrics_.canInnerScrollUp;
    const bool bottom = !startPage && sign > 0 && estimated_ >= metrics_.maxScrollY() - .5f && !metrics_.canInnerScrollDown;
    const bool sameBounce = sign * stretch_ > .01f || (animation_ && sign * animation_->velocity > 0);
    if (repeat && (spaceLatchedSign_ == sign || sameBounce || (!keyboard_ && (top || bottom)))) return;
    if (!repeat && spaceLatchedSign_ != sign) spaceLatchedSign_ = 0;
    double gap = lastSpaceTime_ > 0 ? std::max(0., now - lastSpaceTime_) : std::numeric_limits<double>::infinity();
    if (repeat && lastSpaceSign_ == sign && (keyboard_ || animation_ || gap < .55))
        spaceChain_ = std::min(5.f, spaceChain_ + float(std::clamp(gap, .016, .120)) * 2.4f);
    else spaceChain_ = 0;
    lastSpaceTime_ = now; lastSpaceSign_ = sign;
    if (!keyboard_ && (top || bottom)) {
        spaceLatchedSign_ = sign;
        if (sign * stretch_ > .5f) return;
        const float impact = line ? std::max(750.f, step * 10.f) : std::max(1650.f, step * 2.4f);
        startBounce(sign * std::min(kMaxVelocity, impact), stretch_, now);
        return;
    }
    if (animation_ || isOverscrolling()) { animation_.reset(); force_ = 0; setStretch(0); }
    const float signedStep = sign * step;
    const float cap = singleTapPeak(step);
    if (keyboard_) {
        auto& glide = *keyboard_;
        if (glide.sign == sign) {
            if (repeat) {
                glide.speedCap.reset();
                const float dt = float(std::clamp(gap, .016, .120));
                const float gain = 1 + .70f * spaceChain_ + .16f * spaceChain_ * spaceChain_;
                const float cruise = std::min(kMaxVelocity, step * (line ? 8 + 4.5f * spaceChain_ : 2.8f + 1.45f * spaceChain_));
                const float impulse = signedStep * dt * (line ? 7.5f : 2.5f) * gain;
                const float minLead = cruise / 3.8f;
                const float maxLead = std::max(minLead, step * (line ? 3 + 1.8f * spaceChain_ : 1.35f + .85f * spaceChain_));
                glide.remaining = sign * std::min(std::max(std::abs(glide.remaining + impulse), minLead), maxLead);
                glide.velocity = sign * std::min(std::max(std::abs(glide.velocity), cruise), std::min(kMaxVelocity, kOmega * std::abs(glide.remaining)));
            } else {
                glide.speedCap = cap;
                glide.remaining = sign * std::min(std::abs(glide.remaining + signedStep), step * (line ? 12.f : 7.f));
                glide.velocity = sign * std::min(std::max(std::abs(glide.velocity), step * 3.2f), std::min(cap, kOmega * std::abs(glide.remaining)));
            }
        } else {
            glide.sign = sign; glide.remaining = signedStep;
            glide.speedCap = repeat ? std::nullopt : std::optional<float>(cap);
            glide.velocity = sign * std::min(step * 3.2f, std::min(kMaxVelocity, kOmega * step));
            glide.peak = std::abs(glide.velocity);
        }
        glide.startPage = startPage;
        glide.peak = std::max(glide.peak, std::abs(glide.velocity));
    } else {
        Keyboard glide;
        glide.lastTime = now; glide.sign = sign; glide.remaining = signedStep;
        glide.velocity = sign * std::min(step * 3.2f, std::min(kMaxVelocity, kOmega * step));
        glide.peak = std::abs(glide.velocity);
        glide.startPage = startPage;
        if (!repeat) glide.speedCap = cap;
        keyboard_ = glide;
    }
}

void ElasticScrollEngine::keyboardStep(double now) {
    if (!keyboard_) return;
    auto glide = *keyboard_;
    const double rawDt = now - glide.lastTime;
    const double dt = std::clamp(rawDt > 0 ? rawDt : kFrameTime, 1.0 / 240.0, .050);
    glide.lastTime = now;
    const double e0 = -glide.remaining, v0 = glide.velocity, env = std::exp(-kOmega * dt), c = v0 + kOmega * e0;
    const double e1 = (e0 + c * dt) * env;
    float delta = float(e1 - e0), remaining = float(-e1), v = float((v0 - kOmega * c * dt) * env);
    if (glide.speedCap && std::abs(v) > *glide.speedCap) {
        const float sign = signOf(glide.remaining);
        delta = sign * std::min(std::abs(glide.remaining), *glide.speedCap * float(dt));
        remaining = glide.remaining - delta;
        v = sign * std::min(*glide.speedCap, kOmega * std::abs(remaining));
    }
    glide.remaining = remaining; glide.velocity = v;
    if (glide.sign * v > 0) glide.peak = std::max(glide.peak, std::abs(v));
    const auto phase = glide.emittedBegan ? ScrollPhase::Changed : ScrollPhase::Began;
    glide.emittedBegan = true;
    bool pinned = false;
    if (!glide.startPage) {
        const float margin = std::max(48.f, std::abs(v) * .020f), lead = std::max(48.f, std::abs(v) * .018f);
        if (delta < 0 && !metrics_.canInnerScrollUp && estimated_ + delta <= 0) {
            if (glide.liveTelemetry && metrics_.scrollY > margin) estimated_ = std::max(1.f, metrics_.scrollY - lead);
            else { delta = glide.liveTelemetry ? -std::max(estimated_, metrics_.scrollY) : -estimated_; estimated_ = 0; pinned = glide.sign < 0; }
        } else if (delta > 0 && !metrics_.canInnerScrollDown && estimated_ + delta >= metrics_.maxScrollY()) {
            if (glide.liveTelemetry && metrics_.maxScrollY() - metrics_.scrollY > margin)
                estimated_ = std::min(std::max(0.f, metrics_.maxScrollY() - 1), metrics_.scrollY + lead);
            else {
                delta = glide.liveTelemetry ? std::max(metrics_.maxScrollY() - estimated_, metrics_.maxScrollY() - metrics_.scrollY)
                                             : metrics_.maxScrollY() - estimated_;
                estimated_ = metrics_.maxScrollY(); pinned = glide.sign > 0;
            }
        } else estimated_ = clampScroll(estimated_ + delta);
    }
    const bool settled = std::abs(remaining) <= .30f && std::abs(v) <= 10;
    if (pinned || settled) {
        keyboard_.reset();
        if (settled && !pinned) {
            delta += remaining;
            if (!glide.startPage) estimated_ = clampScroll(estimated_ + remaining);
        }
        if (onSyntheticScroll) {
            if (std::abs(delta) > .001f || phase == ScrollPhase::Began) onSyntheticScroll(-delta, phase);
            onSyntheticScroll(0, ScrollPhase::Ended);
        }
        if (pinned) {
            spaceLatchedSign_ = glide.sign; spaceChain_ = 0;
            const float impact = std::max(std::abs(v), std::min(2200.f, glide.peak * .34f));
            if (impact >= kMinImpact) startBounce(glide.sign * impact, 0, now);
        }
    } else {
        keyboard_ = glide;
        if (onSyntheticScroll) onSyntheticScroll(-delta, phase);
    }
}
void ElasticScrollEngine::stepAnimation(double now) {
    advanceRubberBand(now);
    keyboardStep(now);
}

} // namespace safarium
