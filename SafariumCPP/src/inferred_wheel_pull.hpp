#pragma once

#include <algorithm>
#include <cmath>

namespace safarium {

// Extra resistance for large wheel batches. The inverse lets a new gesture
// pick up the exact visible displacement, even midway through a return.
class InferredWheelPull {
public:
    explicit InferredWheelPull(float reach)
        : start_(std::min(46.f, reach * .6f)), range_(reach - start_) {}

    float compress(float raw) const {
        const float excess = std::abs(raw) - start_;
        if (excess <= 0) return raw;
        return std::copysign(start_ + range_ * excess / (range_ + excess), raw);
    }

    float expand(float visible) const {
        const float excess = std::abs(visible) - start_;
        if (excess <= 0) return visible;
        return std::copysign(start_ + range_ * excess / std::max(.01f, range_ - excess), visible);
    }

private:
    float start_, range_;
};

} // namespace safarium
