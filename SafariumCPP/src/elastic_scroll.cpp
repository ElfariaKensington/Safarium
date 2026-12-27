#include "elastic_scroll.hpp"

#include <algorithm>
#include <cmath>

namespace safarium {
namespace {
using Phase = lg::ScrollPhase;
constexpr float epsilon = .001f;
constexpr float rate = 20.f;
// Longer than the host's normal wheel end delay. This guard only applies
// to phase-less input and never releases a held native touch.
constexpr double missingWheelEnd = .115;

bool momentum(Phase p) {
    return p == Phase::MomentumBegan || p == Phase::MomentumChanged || p == Phase::MomentumEnded;
}

// Keep short travel proportional to the viewport. After the transition,
// integrate dx/du = slope * (remaining / span)^4. Position and slope
// agree at the join, without a hard stop or an accumulated force counter.
float pull(float x, float distance, float height) {
    using E = ElasticScrollEngine;
    const float limit = std::clamp(height * .10f, 48.f, 110.f);
    const float join = std::min(limit * .58f, height * .06f);
    if (x < join) {
        const float start = E::hyperbolicReboundDelta(x, height);
        const float used = E::hyperbolicReboundDelta(join, height) - start;
        if (distance <= used) return E::hyperbolicElasticDelta(start + distance, height);
        distance -= used;
        x = join;
    }
    const double ratio = 1. - join / height;
    const double slope = E::kHyperbolicCoefficient * ratio * ratio;
    const double span = limit - join;
    const double remaining = std::max(0., (limit - x) / span);
    const double scale = std::cbrt(1. + 3. * slope * distance / span * remaining * remaining * remaining);
    return std::max(x, float(limit - span * remaining / scale));
}
} // namespace

float PageScrollMetrics::maxScrollY() const { return std::max(0.f, contentHeight - viewportHeight); }
bool PageScrollMetrics::isVerticallyScrollable() const { return maxScrollY() > .5f; }
bool PageScrollMetrics::isAtTopEdge(float tolerance) const { return !canInnerScrollUp && scrollY <= tolerance; }
bool PageScrollMetrics::isAtBottomEdge(float tolerance) const { return !canInnerScrollDown && scrollY >= maxScrollY() - tolerance; }

float ElasticScrollEngine::hyperbolicElasticDelta(float force, float viewport, float coefficient) {
    if (viewport <= 0 || coefficient <= 0) return 0;
    return force * coefficient / (1.f + std::abs(force) * coefficient / viewport);
}

float ElasticScrollEngine::hyperbolicReboundDelta(float stretch, float viewport, float coefficient) {
    if (viewport <= 0 || coefficient <= 0) return 0;
    return stretch / (coefficient * std::max(epsilon, 1.f - std::abs(stretch) / viewport));
}

float ElasticScrollEngine::elasticDelta(float initial, float velocity, double seconds) {
    // Closed-form critically damped return, evaluated against the event
    // clock so missed frames never stretch or restart the animation.
    const double t = std::max(0., seconds);
    return float((initial + (rate * initial - velocity) * t) * std::exp(-rate * t));
}

void ElasticScrollEngine::updateMetrics(PageScrollMetrics m, bool sync, double now) {
    const float scale = std::max(.01f, m.pageScale * m.pageZoomFactor);
    m.scrollY *= scale;
    m.contentHeight *= scale;
    m.viewportHeight *= m.pageZoomFactor;
    m.scrollY = std::clamp(m.scrollY, 0.f, m.maxScrollY());
    const bool first = metrics_.viewportHeight <= 0;
    const bool resized = std::abs(metrics_.maxScrollY() - m.maxScrollY()) > .5f;
    metrics_ = m;
    estimated_ = std::clamp(estimated_, 0.f, m.maxScrollY());
    // During a pull the renderer may still report the previous frame.
    // Keep the edge anchored until a new layout or a genuine reposition.
    if (!first && !sync) return;
    if (offset_ != 0) {
        const bool atEdge = offset_ > 0 ? m.isAtTopEdge() : m.isAtBottomEdge();
        if (atEdge) {
            estimated_ = offset_ > 0 ? 0 : m.maxScrollY();
            return;
        }
        if (!resized && !m.synchronousPosition && now - inputTime_ < .15) return;
        offset_ = 0;
        release_.reset();
        wheel_ = {};
    }
    if (!keyboard_ || first) estimated_ = m.scrollY;
}

bool ElasticScrollEngine::isOverscrolling() const { return offset_ != 0; }
bool ElasticScrollEngine::isElasticInteractionActive() const {
    return tracking_ || pending_ || arrival_ || release_ || isOverscrolling() || keyboard_.has_value();
}

void ElasticScrollEngine::resetImmediately() {
    finishGlide();
    arrival_.reset();
    innerUp_ = innerDown_ = false;
    tracking_ = pending_ = sentDirect_ = sentMomentum_ = false;
    offset_ = speed_ = coastSign_ = 0;
    idleAt_ = 0;
    inputTime_ = -1;
    wheel_ = {};
    release_.reset();
    estimated_ = metrics_.scrollY;
}

bool ElasticScrollEngine::Envelope::sample(float magnitude, double time) {
    if (coasting) {
        minimum = std::min(minimum, magnitude);
        if (magnitude <= minimum * 1.35f + 1.f) return true;
        *this = {};
    }
    // Reject single steps to a different speed. Inertial delivery tapers
    // over time, whereas a slow second pull can hold a new constant level.
    if (magnitude >= previous || magnitude < previous * .66f) {
        fallingSince = -1;
    } else if (fallingSince < 0) {
        onset = previous;
        fallingSince = time;
    } else if (time - fallingSince >= .060 && magnitude <= onset * .76f) {
        minimum = magnitude;
        coasting = true;
    }
    previous = magnitude;
    return coasting;
}

void ElasticScrollEngine::letGo(double now, float speed) {
    idleAt_ = 0;
    if (offset_ == 0 || release_) return;
    if (reducedMotion) { offset_ = 0; return; }
    const float outward = std::clamp(speed / offset_, -rate, rate);
    release_ = Return{now, offset_, outward * offset_};
}

void ElasticScrollEngine::movePaper(float delta, bool wheel, double now) {
    const float previous = offset_;
    const float height = std::max(1.f, metrics_.viewportHeight);
    float amount;
    if (wheel) {
        amount = pull(std::abs(offset_), std::abs(delta), height);
    } else {
        const float force = hyperbolicReboundDelta(std::abs(offset_), height);
        amount = hyperbolicElasticDelta(force + std::abs(delta), height);
    }
    offset_ = std::copysign(amount, delta);
    const double dt = now - inputTime_;
    speed_ = dt > .001 && dt < .08 ? float((offset_ - previous) / dt) : 0;
}

ElasticScrollResult ElasticScrollEngine::handle(const lg::InputEvent& e, double now) {
    ElasticScrollResult r;
    const auto phase = e.phase;
    const bool inertia = momentum(phase);
    // Some desktop mouse drivers report Changed without a matching Ended.
    // Only a physical precision gesture can stay held indefinitely.
    const bool wheel = e.inferredWheelPhase || phase == Phase::Unspecified || (!e.precise && !inertia);
    if (phase == Phase::MayBegin) {
        pending_ = true;
        return r;
    }
    if (phase == Phase::Ended || phase == Phase::Cancelled || phase == Phase::MomentumEnded) {
        tracking_ = pending_ = false;
        innerUp_ = innerDown_ = false;
        wheel_ = {};
        coastSign_ = 0;
        r.consumed = !(inertia ? sentMomentum_ : sentDirect_);
        r.handled = isOverscrolling();
        sentDirect_ = sentMomentum_ = false;
        letGo(now, wheel || now - inputTime_ > .04 || phase == Phase::Cancelled ? 0 : speed_);
        return r;
    }
    if (phase == Phase::Began) {
        idleAt_ = 0;
        pending_ = false;
        arrival_.reset();
        innerUp_ = metrics_.canInnerScrollUp;
        innerDown_ = metrics_.canInnerScrollDown;
        sentDirect_ = sentMomentum_ = false;
        wheel_ = {};
        coastSign_ = 0;
        tracking_ = true;
        speed_ = 0;
        release_.reset();
    }
    if (reducedMotion) {
        arrival_.reset();
        offset_ = 0;
        release_.reset();
    }
    if (e.dy == 0 || (offset_ == 0 && std::abs(e.dx) > std::abs(e.dy))) {
        if (phase == Phase::Began) sentDirect_ = true;
        return r;
    }
    finishGlide();
    r.handled = true;
    tracking_ = phase != Phase::Unspecified;
    float dy = e.dy;
    if (inertia && (offset_ != 0 || coastSign_ != 0)) {
        const float sign = coastSign_ != 0 ? coastSign_ : offset_;
        if (dy * sign > 0) {
            coastSign_ = sign;
            letGo(now);
            r.consumed = true;
            return r;
        }
        arrival_.reset();
        coastSign_ = offset_ = 0;
    }
    if (wheel && !reducedMotion) {
        if (dy * coastSign_ < 0 || dy * offset_ < 0 || now - inputTime_ > .12) {
            wheel_ = {};
            coastSign_ = 0;
        }
        if ((offset_ || wheel_.coasting) && wheel_.sample(std::abs(dy), now)) {
            coastSign_ = std::copysign(1.f, dy);
            letGo(now);
            r.consumed = true;
            inputTime_ = now;
            return r;
        }
        coastSign_ = 0;
    }
    release_.reset();
    idleAt_ = 0;

    // Unwind the *displayed* gap before handing remaining travel to the
    // document. A long pull never creates invisible debt on reversal.
    if (dy * offset_ < 0) {
        const float take = std::copysign(std::min(std::abs(offset_), std::abs(dy)), dy);
        offset_ += take;
        dy -= take;
        speed_ = 0;
    }
    const bool inner = dy > 0 ? innerUp_ || metrics_.canInnerScrollUp
                              : innerDown_ || metrics_.canInnerScrollDown;
    float forwarded = dy;
    if (!inner && dy != 0) {
        const float next = std::clamp(estimated_ - dy, 0.f, metrics_.maxScrollY());
        forwarded = estimated_ - next;
        estimated_ = next;
        const float excess = dy - forwarded;
        if (std::abs(excess) > epsilon && !reducedMotion && metrics_.viewportHeight > 0) {
            const bool painted = excess > 0 ? metrics_.isAtTopEdge() : metrics_.isAtBottomEdge();
            if (inertia) coastSign_ = std::copysign(1.f, excess);
            if (inertia && !metrics_.synchronousPosition && !painted) {
                arrival_ = Arrival{now + .09, excess};
                forwarded = dy;
            } else {
                if (wheel && phase != Phase::Unspecified && wheel_.previous == 0)
                    wheel_.sample(std::abs(excess), now);
                movePaper(excess, wheel, now);
                if (inertia) letGo(now, speed_);
            }
        } else if (reducedMotion) forwarded = dy;
    }
    if (phase == Phase::Unspecified && offset_ != 0) idleAt_ = now + .08;
    inputTime_ = now;
    r.consumed = std::abs(forwarded) < epsilon;
    if (!r.consumed) {
        if (std::abs(e.dy - forwarded) > epsilon) r.residualDeltaY = forwarded;
        if (inertia) {
            r.synthesizeMomentumBegan = !sentMomentum_ && phase != Phase::MomentumBegan;
            sentMomentum_ = true;
        } else if (phase != Phase::Unspecified) {
            r.synthesizeBegan = !sentDirect_ && phase != Phase::Began;
            sentDirect_ = true;
        }
    }
    return r;
}

void ElasticScrollEngine::stepAnimation(double now) {
    advanceGlide(now);
    if (tracking_ && wheel_.previous > 0 && now >= inputTime_ + missingWheelEnd) {
        tracking_ = false;
        innerUp_ = innerDown_ = false;
        wheel_ = {};
        coastSign_ = 0;
        letGo(inputTime_ + missingWheelEnd);
    }
    if (arrival_) {
        const float delta = arrival_->excess;
        const float velocity = arrival_->keyVelocity;
        const bool ready = (velocity ? velocity : delta) > 0 ? metrics_.isAtTopEdge() : metrics_.isAtBottomEdge();
        if (now >= arrival_->deadline || reducedMotion) {
            arrival_.reset();
        } else if (ready && velocity) {
            arrival_.reset();
            keyboardImpact(velocity, now);
        } else if (ready && arrival_->presented) {
            arrival_.reset();
            movePaper(delta, false, now);
            letGo(now);
        } else {
            arrival_->presented = ready;
        }
    }
    if (idleAt_ > 0 && now >= idleAt_) letGo(idleAt_);
    if (!release_) return;
    const auto s = *release_;
    offset_ = elasticDelta(s.origin, -s.speed, now - s.start);
    // A keyboard impact starts at zero. Its displacement grows until
    // t = 1/rate, even if the first sample is below the settle threshold.
    const bool launching = s.origin == 0 && now - s.start < 1. / rate;
    if ((!launching && std::abs(offset_) < .05f) || reducedMotion) {
        offset_ = 0;
        release_.reset();
    }
}

float ElasticScrollEngine::pageStepDistance(bool start) const {
    const float height = metrics_.viewportHeight - (start ? 0 : obscuredTopInset);
    return std::max(0.f, height - std::min(height * .125f, 40.f));
}

void ElasticScrollEngine::finishGlide() {
    if (!keyboard_) return;
    keyboard_.reset();
    if (onSyntheticScroll) onSyntheticScroll(0, Phase::Ended);
}

void ElasticScrollEngine::interruptKeyboardScroll() {
    finishGlide();
    if (arrival_ && arrival_->keyVelocity) arrival_.reset();
}

void ElasticScrollEngine::keyboardImpact(float velocity, double now) {
    if (reducedMotion) return;
    const bool painted = velocity > 0 ? metrics_.isAtTopEdge() : metrics_.isAtBottomEdge();
    if (!metrics_.synchronousPosition && !painted) {
        // A web page may consume the last wheel delta or move its edge.
        // Wait for the actual boundary before translating the native view.
        arrival_ = Arrival{now + .15, 0, false, velocity};
        return;
    }
    inputTime_ = now;
    release_ = Return{now, 0, velocity};
}

void ElasticScrollEngine::advanceGlide(double now) {
    if (!keyboard_) return;
    const auto g = *keyboard_;
    const float t = float(std::clamp((now - g.start) / g.duration, 0., 1.));
    const float travel = g.to - g.from;
    const float limit = metrics_.maxScrollY();
    const bool hit = !g.inner && (travel > 0 ? g.to >= limit : g.to <= 0);
    // A held key retargets the same cubic at its current velocity. At an
    // edge continue along the midpoint tangent into the rebound.
    const float u = hit ? std::min(t, .5f) : t;
    const float slope = (1 - u) * (6 * u + g.initialSlope * (1 - 3 * u));
    const float progress = u*u*(3 - 2*u) + g.initialSlope*u*(1-u)*(1-u) + (t-u)*slope;
    keyboard_->velocity = travel * slope / float(g.duration);
    const float raw = g.from + travel * progress;
    const float y = g.inner ? raw : std::clamp(raw, 0.f, limit);
    const float delta = g.applied - y;
    keyboard_->applied = y;
    estimated_ = g.inner ? metrics_.scrollY : y;
    if (onSyntheticScroll && delta) onSyntheticScroll(delta, Phase::Changed);
    if (hit && (travel > 0 ? y >= limit : y <= 0)) {
        finishGlide();
        const float speed = std::abs(travel) * slope / float(g.duration);
        // Limit the peak stretch to about a tenth of the viewport even
        // when a held key has queued several steps.
        const float cap = std::max(750.f, metrics_.viewportHeight * 5.4f);
        keyboardImpact(std::copysign(std::clamp(speed, 500.f, cap), -travel), now);
    } else if (t >= 1) finishGlide();
}

void ElasticScrollEngine::triggerSpaceScroll(int direction, bool repeat, bool start, bool line, double now) {
    if (!direction || metrics_.viewportHeight <= 0) return;
    advanceGlide(now);
    const float distance = line ? 40.f : pageStepDistance(start);
    if (distance <= 0) return;
    const bool inner = direction > 0 ? metrics_.canInnerScrollUp : metrics_.canInnerScrollDown;
    const float edge = direction > 0 ? 0.f : metrics_.maxScrollY();
    const bool pinned = !inner && std::abs(estimated_ - edge) <= .5f;
    if ((pinned && repeat) || (release_ && direction * release_->speed > 0) ||
        (arrival_ && direction * arrival_->keyVelocity > 0)) return;
    arrival_.reset();
    release_.reset();
    offset_ = 0;
    if (pinned) {
        finishGlide();
        keyboardImpact(direction * (line ? 750.f : std::max(1650.f, distance * 2.4f)), now);
        return;
    }
    const bool extend = repeat && keyboard_ && keyboard_->inner == inner &&
                        direction * (keyboard_->from - keyboard_->to) > 0;
    if (extend && !inner && direction * (edge - keyboard_->to) >= 0) return;
    const float from = inner ? 0.f : estimated_;
    const float remaining = extend ? keyboard_->to - keyboard_->applied : 0.f;
    const float target = from + remaining - direction * distance;
    if (!keyboard_ && onSyntheticScroll) onSyntheticScroll(0, Phase::Began);
    const double duration = line ? .12 : .24;
    // The monotone Hermite bound prevents overshoot on a shorter next step.
    const float slope = keyboard_ && target != from
        ? std::clamp(keyboard_->velocity * float(duration) / (target - from), 0.f, 3.f) : 0.f;
    keyboard_ = Glide{now, duration, from, target, from, inner, slope};
    if (reducedMotion) advanceGlide(now + 1);
}
} // namespace safarium
