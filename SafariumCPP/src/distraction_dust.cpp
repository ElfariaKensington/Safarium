#include "distraction_dust.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>
#include <random>

namespace safarium {
using namespace lg;

namespace {

class FastRNG {
public:
    explicit FastRNG(uint64_t seed) : state_(seed ? seed : 0x9E3779B97F4A7C15ULL) {}
    float unit() {
        state_ ^= state_ >> 12;
        state_ ^= state_ << 25;
        state_ ^= state_ >> 27;
        return float((state_ * 0x2545F4914F6CDD1DULL) >> 40) * (1.f / 16777216.f);
    }
    float range(float low, float high) { return low + (high - low) * unit(); }
private:
    uint64_t state_;
};

float fract(float x) { return x - std::floor(x); }

float hash21(Vec2 p) {
    p = {fract(p.x * 123.34f), fract(p.y * 456.21f)};
    const float dot = p.x * (p.x + 45.32f) + p.y * (p.y + 45.32f);
    return fract((p.x + dot) * (p.y + dot));
}

float noise2D(Vec2 p) {
    Vec2 i{std::floor(p.x), std::floor(p.y)};
    Vec2 f{fract(p.x), fract(p.y)};
    Vec2 u{f.x * f.x * (3 - 2 * f.x), f.y * f.y * (3 - 2 * f.y)};
    return lerpf(lerpf(hash21(i), hash21(i + Vec2{1, 0}), u.x),
                 lerpf(hash21(i + Vec2{0, 1}), hash21(i + Vec2{1, 1}), u.x), u.y);
}

Vec2 curl2D(Vec2 p) {
    constexpr float eps = .08f;
    const float dy = (noise2D(p + Vec2{0, eps}) - noise2D(p - Vec2{0, eps})) / (2 * eps);
    const float dx = (noise2D(p + Vec2{eps, 0}) - noise2D(p - Vec2{eps, 0})) / (2 * eps);
    return {dy, -dx};
}

float smooth(float low, float high, float x) {
    float t = clampf((x - low) / (high - low), 0, 1);
    return t * t * (3 - 2 * t);
}

float linearToSRGB(float value) {
    value = std::max(0.f,value);
    return value <= .0031308f ? value * 12.92f : 1.055f * std::pow(value, 1.f / 2.4f) - .055f;
}

bool validRect(Rect r) {
    return r.w > 0 && r.h > 0 && std::isfinite(r.x) && std::isfinite(r.y) &&
        std::isfinite(r.right()) && std::isfinite(r.bottom());
}

struct RasterParticle {
    Vec2 position;
    float radius;
    float alpha;
    std::array<float, 3> rgb;
    bool mist;
};

void composite(std::array<float,4>& dst, const std::array<float,3>& rgb, float alpha) {
    const float inverse = 1.f - alpha;
    for (int c = 0; c < 3; ++c) dst[c] = rgb[c] * alpha + dst[c] * inverse;
    dst[3] = alpha + dst[3] * inverse;
}

} // namespace

bool DistractionDustOverlay::spawnBurst(Rect rect, double now, uint64_t seed, float headroom) {
    if (!validRect(rect) || rect.w < 4 || rect.h < 4 || !std::isfinite(now)) return false;
    if (!std::isfinite(headroom)) headroom = 1.85f;
    headroom = clampf(headroom, 1.6f, 2.4f);
    if (!seed) {
        std::random_device random;
        seed = (uint64_t(random()) << 32) ^ uint64_t(random());
    }
    FastRNG rng(seed);
    const float w = rect.w, h = rect.h;
    const double perimeterDouble = 2.0 * (double(w) + h);
    const float perimeter = float(perimeterDouble);
    if (!std::isfinite(perimeter)) return false;
    const int bodyCount = int(std::clamp(double(w) * h / 1.4, 5500.0, 66000.0));
    const int borderCount = int(std::clamp(perimeterDouble * 3.8, 1800.0, 12000.0));
    std::vector<Particle> mist, silver, white;
    const int total = bodyCount + borderCount;
    mist.reserve(total / 5 + 64);
    silver.reserve(total * 2 / 5 + 64);
    white.reserve(total * 2 / 5 + 128);

    // Perimeter: edge-normal puff with ragged initial jitter, then diagonal sweep.
    for (int i = 0; i < borderCount; ++i) {
        const float u = rng.range(0, perimeter);
        Vec2 point, outward;
        if (u < w) {
            point = {rect.x + u, rect.y};
            outward = {rng.range(-.30f, .55f), rng.range(-1.35f, -.45f)};
        } else if (u < w + h) {
            point = {rect.right(), rect.y + (u - w)};
            outward = {rng.range(.45f, 1.45f), rng.range(-1.05f, -.15f)};
        } else if (u < 2 * w + h) {
            point = {rect.x + (u - w - h), rect.bottom()};
            outward = {rng.range(-.20f, .65f), rng.range(-.45f, .25f)};
        } else {
            point = {rect.x, rect.y + (u - 2 * w - h)};
            outward = {rng.range(-.85f, .20f), rng.range(-.95f, -.15f)};
        }
        const float ux = clampf((point.x - rect.x) / w, 0, 1);
        const float uy = clampf((point.y - rect.y) / h, 0, 1);
        const float delay = (.65f * ux + .35f * (1 - uy)) * .16f + rng.range(0, .04f);
        const float speed = rng.range(28, 72);
        const Vec2 origin = point + Vec2{rng.range(-8, 8), rng.range(-8, 8)};
        const Vec2 velocity = outward * speed + Vec2{rng.range(45, 125), rng.range(-75, -25)};
        const float phase = rng.unit(), roll = rng.unit();
        if (roll < .22f) {
            mist.push_back({origin, velocity * .92f, delay, rng.range(.58f, .88f), phase, rng.range(5.2f, 9.8f),
                            rng.range(.46f, .68f), rng.range(.48f, .68f), Kind::mist});
        } else if (roll < .60f) {
            silver.push_back({origin, velocity, delay, rng.range(.76f, 1.15f), phase, rng.range(1.7f, 3.3f),
                              rng.range(.80f, 1.f), rng.range(.38f, .64f), Kind::silver});
        } else {
            white.push_back({origin, velocity * 1.06f, delay, rng.range(.78f, 1.18f), phase, rng.range(1.6f, 3.2f),
                             rng.range(.86f, 1.f), headroom * rng.range(.92f, 1.12f), roll > .88f ? Kind::rim : Kind::white});
        }
    }

    // Interior: dense frosted sheet, lower-left releases before upper-right.
    for (int i = 0; i < bodyCount; ++i) {
        const float rx = rng.range(0, w), ry = rng.range(0, h);
        const float ux = rx / w, uy = ry / h;
        const float delay = (.65f * ux + .35f * (1 - uy)) * .17f + rng.range(0, .05f);
        const Vec2 origin{rect.x + rx, rect.y + ry};
        const Vec2 velocity{
            rng.range(65, 175) + (ux - .5f) * rng.range(24, 64),
            rng.range(-125, -45) + (uy - .5f) * rng.range(-16, 14)
        };
        const float phase = rng.unit(), roll = rng.unit();
        if (roll < .22f) {
            mist.push_back({origin, velocity * .90f, delay, rng.range(.55f, .86f), phase, rng.range(5.4f, 10.4f),
                            rng.range(.46f, .70f), rng.range(.46f, .66f), Kind::mist});
        } else if (roll < .62f) {
            silver.push_back({origin, velocity, delay, rng.range(.74f, 1.14f), phase, rng.range(1.7f, 3.3f),
                              rng.range(.78f, 1.f), rng.range(.38f, .65f), Kind::silver});
        } else {
            white.push_back({origin, velocity * 1.06f, delay, rng.range(.76f, 1.18f), phase, rng.range(1.6f, 3.1f),
                             rng.range(.84f, 1.f), headroom * rng.range(.90f, 1.12f), Kind::white});
        }
    }

    Burst burst{now, rng.range(0, 100), {}};
    burst.particles.reserve(total);
    burst.particles.insert(burst.particles.end(), mist.begin(), mist.end());
    burst.particles.insert(burst.particles.end(), silver.begin(), silver.end());
    burst.particles.insert(burst.particles.end(), white.begin(), white.end());
    bursts_.push_back(std::move(burst));
    return true;
}

void DistractionDustOverlay::tick(double now) {
    if (!std::isfinite(now)) return;
    std::erase_if(bursts_, [&](const Burst& burst) { return now - burst.startTime >= burstDuration; });
    if (bursts_.empty()) image_ = {};
}

void DistractionDustOverlay::clearAll() {
    bursts_.clear();
    image_ = {};
}

size_t DistractionDustOverlay::particleCount() const {
    size_t count = 0;
    for (const auto& burst : bursts_) count += burst.particles.size();
    return count;
}

DustFrame DistractionDustOverlay::renderFrame(Rect clip, double now, float backingScale) {
    if (!validRect(clip) || !std::isfinite(now)) return {};
    tick(now);
    if (bursts_.empty()) return {};
    float scale = std::isfinite(backingScale) ? clampf(backingScale, 1.f, 2.f) : 1.f;
    std::vector<RasterParticle> visible;
    visible.reserve(particleCount());
    float left = clip.right(), top = clip.bottom(), right = clip.x, bottom = clip.y;
    float maxLinear = 1.f;

    // Preserve layer order within each individual burst, as in the Metal draw sequence.
    for (const auto& burst : bursts_) {
        const float elapsed = float(std::max(0.0, now - burst.startTime));
        const float fadeIn = smooth(0, .025f, elapsed);
        if (fadeIn <= .004f) continue;
        const float initialPuff = smooth(0, .06f, elapsed);
        const float rimShift = smooth(0, .28f, elapsed);
        for (const auto& p : burst.particles) {
            const float progress = std::max(0.f, elapsed - p.delay) / std::max(.05f, p.life);
            if (progress >= 1) continue;
            const float fadeOut = std::pow(std::max(0.f, 1 - smooth(.14f, 1, progress)), 1.45f);
            const float phase = p.phase * float(2 * std::numbers::pi_v<double>);
            const float alpha = p.peakAlpha * fadeIn * fadeOut * (.84f + .16f * std::sin(elapsed * 21 + phase));
            if (alpha <= .004f) continue;
            const float ease = 1 - std::pow(1 - progress, 1.85f);
            const Vec2 macro = curl2D(p.origin * .019f + Vec2{burst.seedOffset, elapsed * .50f});
            const Vec2 micro = curl2D(p.origin * .062f + Vec2{elapsed * .95f, -burst.seedOffset * .7f});
            const Vec2 flutter{std::sin(elapsed * 8.5f + phase) * 3.f, std::cos(elapsed * 7.f + phase * 1.3f) * 2.5f};
            const Vec2 position = p.origin + p.velocity * ease + Vec2{70, -58} * (progress * progress) +
                macro * (8 * initialPuff + 36 * ease) + micro * (4 * initialPuff + 15 * ease) + flutter * progress;
            if (!std::isfinite(position.x) || !std::isfinite(position.y)) continue;
            const bool mist = p.kind == Kind::mist;
            const float size = p.size * (mist ? 1 + progress * .35f : 1 - progress * .30f);
            const float radius = std::max(1.5f / scale, size) / 2;
            if (position.x + radius <= clip.x || position.x - radius >= clip.right() ||
                position.y + radius <= clip.y || position.y - radius >= clip.bottom()) continue;

            std::array<float, 3> rgb;
            switch (p.kind) {
            case Kind::white:
                rgb = {p.exposure, p.exposure, p.exposure};
                break;
            case Kind::silver:
                rgb = {.92f * p.exposure, .96f * p.exposure, 1.02f * p.exposure};
                break;
            case Kind::mist:
                rgb = {.94f * p.exposure, .97f * p.exposure, 1.02f * p.exposure};
                break;
            case Kind::rim: {
                const float exposure = lerpf(1.05f, p.exposure, rimShift);
                rgb = {lerpf(.30f, 1.f, rimShift) * exposure,
                       lerpf(.62f, 1.f, rimShift) * exposure, exposure};
                break;
            }
            }
            maxLinear = std::max({maxLinear,rgb[0],rgb[1],rgb[2]});
            visible.push_back({position, radius, alpha, rgb, mist});
            left = std::min(left, position.x - radius);
            right = std::max(right, position.x + radius);
            top = std::min(top, position.y - radius);
            bottom = std::max(bottom, position.y + radius);
        }
    }
    if (visible.empty()) return {};

    left = std::max(clip.x, left);
    right = std::min(clip.right(), right);
    top = std::max(clip.y, top);
    bottom = std::min(clip.bottom(), bottom);
    if (right <= left || bottom <= top) return {};

    // Cap the portable image's allocation and crop it to the actual particle envelope.
    const double area = double(right - left) * (bottom - top);
    scale = float(std::min<double>(scale, std::sqrt(4000000.0 / std::max(1.0, area))));
    scale = std::min(scale, 4096.f / std::max(right - left, bottom - top));
    if (!std::isfinite(scale) || scale <= 0) return {};
    const int width = std::max(1, int(std::ceil((right - left) * scale)));
    const int height = std::max(1, int(std::ceil((bottom - top) * scale)));
    const Rect frame{left, top, right - left, bottom - top};
    const float sx = width / frame.w, sy = height / frame.h;
    std::vector<std::array<float,4>> linearPixels(size_t(width) * height);

    for (const auto& p : visible) {
        const float cx = (p.position.x - frame.x) * sx, cy = (p.position.y - frame.y) * sy;
        const float rx = p.radius * sx, ry = p.radius * sy;
        const int x0 = std::max(0, int(std::floor(cx - rx))), x1 = std::min(width, int(std::ceil(cx + rx)));
        const int y0 = std::max(0, int(std::floor(cy - ry))), y1 = std::min(height, int(std::ceil(cy + ry)));
        const float inner = p.mist ? .12f : .32f;
        for (int y = y0; y < y1; ++y) {
            const float dy = (y + .5f - cy) / ry;
            for (int x = x0; x < x1; ++x) {
                const float dx = (x + .5f - cx) / rx;
                const float r2 = dx * dx + dy * dy;
                if (r2 > 1) continue;
                const float shape = 1 - smooth(inner, 1.f, std::sqrt(r2));
                const float alpha = p.alpha * shape;
                if (alpha <= 0) continue;
                composite(linearPixels[size_t(y) * width + x], p.rgb, alpha);
            }
        }
    }

    // The source Metal shader composites premultiplied linear HDR. Preserve
    // the resulting exposure when packing for the existing RGBA8 image API:
    // its floating-point image tint restores the extended-sRGB range in the
    // compositor, independently of alpha.
    const float gain = linearToSRGB(maxLinear);
    constexpr size_t samples = 4096;
    std::array<float,samples + 1> transfer{};
    for (size_t i = 0; i <= samples; ++i)
        transfer[i] = linearToSRGB(maxLinear * float(i) / float(samples)) / gain;
    std::vector<uint8_t> pixels(linearPixels.size() * 4,0);
    for (size_t i = 0; i < linearPixels.size(); ++i) {
        const auto& pixel = linearPixels[i];
        const int alpha = int(std::lround(clampf(pixel[3],0,1) * 255));
        if (!alpha) continue;
        for (int c = 0; c < 3; ++c) {
            const float sample = clampf(pixel[c] / (pixel[3] * maxLinear),0,1) * float(samples);
            const size_t lower = std::min(samples - 1,size_t(sample));
            const float encoded = lerpf(transfer[lower],transfer[lower + 1],sample - float(lower));
            pixels[i * 4 + c] = uint8_t(std::lround(clampf(encoded,0,1) * alpha));
        }
        pixels[i * 4 + 3] = uint8_t(alpha);
    }

    if (!image_ || image_.width() != width || image_.height() != height)
        image_ = Image::fromPixels(width, height, pixels, PixelFormat::PremultipliedRGBA8);
    else if (!image_.update(pixels, PixelFormat::PremultipliedRGBA8))
        return {};
    return {image_, frame, visible.size(), gain};
}

void DistractionDustOverlay::draw(const ElementContext&, DrawList& out, Rect clip, double now, float backingScale) {
    auto frame = renderFrame(clip, now, backingScale);
    if (!frame) return;
    ImageStyle style;
    style.layer = ImageLayer::Main;
    style.scale = ImageScale::Stretch;
    style.clipRect = {clip.x, clip.y, clip.w, clip.h};
    style.tint = Vec4::rgba(frame.extendedRangeGain,frame.extendedRangeGain,frame.extendedRangeGain,1.f);
    out.drawImage(frame.image, frame.frame, style);
}

} // namespace safarium
