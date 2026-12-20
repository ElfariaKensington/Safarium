#pragma once

#include "platform.hpp"
#include "elements.hpp"
#include <cstdint>
#include <vector>

namespace safarium {

struct DustFrame {
    lg::Image image;
    lg::Rect frame;
    size_t visibleParticles = 0;
    float extendedRangeGain = 1.f;
    explicit operator bool() const { return static_cast<bool>(image); }
};

// Portable image-backed equivalent of the source Metal sand-cloud overlay.
class DistractionDustOverlay {
public:
    static constexpr double burstDuration = 1.44;
    bool spawnBurst(lg::Rect rect, double now, uint64_t seed = 0, float headroom = 1.85f);
    void tick(double now);
    void clearAll();
    bool active() const { return !bursts_.empty(); }
    size_t particleCount() const;
    size_t burstCount() const { return bursts_.size(); }

    DustFrame renderFrame(lg::Rect clip, double now, float backingScale = 1.f);
    void draw(const lg::ElementContext&, lg::DrawList&, lg::Rect clip, double now, float backingScale = 1.f);

private:
    enum class Kind : uint8_t { white, silver, mist, rim };
    struct Particle {
        lg::Vec2 origin, velocity;
        float delay, life, phase, size, peakAlpha, exposure;
        Kind kind;
    };
    struct Burst {
        double startTime;
        float seedOffset;
        std::vector<Particle> particles;
    };
    std::vector<Burst> bursts_;
    lg::Image image_;
};

} // namespace safarium
