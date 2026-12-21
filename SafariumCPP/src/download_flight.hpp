#pragma once

#include "elements.hpp"
#include "image.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <vector>

namespace safarium {

// Cross-platform port of macOS SafariDownloadFlyImage + fallback Bezier flight.
// On Linux and Windows, targets the toolbar Downloads button instead of the Dock.
class DownloadButtonFlight {
  public:
    static constexpr float kCanvasPt = 96.0f;
    static constexpr float kDurationSec = 0.68f;

    void start(lg::Vec2 originPt, lg::Vec2 targetPt) {
        Flight f;
        f.origin = originPt;
        f.target = targetPt;
        f.elapsed = 0.0f;
        flights_.push_back(f);
    }

    bool active() const { return !flights_.empty(); }

    void tick(float dt, bool reducedMotion, const std::function<void()>& onLand) {
        if (flights_.empty()) return;
        if (reducedMotion) {
            flights_.clear();
            if (onLand) onLand();
            return;
        }
        bool landed = false;
        for (auto it = flights_.begin(); it != flights_.end();) {
            it->elapsed += std::max(0.0f, dt);
            if (it->elapsed >= kDurationSec) {
                it = flights_.erase(it);
                landed = true;
            } else {
                ++it;
            }
        }
        if (landed && onLand) onLand();
    }

    void draw(const lg::ElementContext& ctx, lg::DrawList& out, lg::Vec2 currentTargetPt) const {
        if (flights_.empty()) return;
        const lg::Image& img = compassImage();
        if (!img) return;
        lg::ImageStyle style;
        style.layer = lg::ImageLayer::Overlay;
        style.scale = lg::ImageScale::Fit;
        for (const auto& f : flights_) {
            const float t = lg::clampf(f.elapsed / kDurationSec, 0.0f, 1.0f);
            const lg::Vec2 s = f.origin;
            const lg::Vec2 e = (currentTargetPt.x > 1.0f || currentTargetPt.y > 1.0f) ? currentTargetPt : f.target;
            const float dist = std::hypot(e.x - s.x, e.y - s.y);
            // In top-down window coordinates, subtracting rise arcs upward.
            float rise1 = dist * 0.315f;
            float rise2 = dist * 0.93f;
            auto bezier = [&](float u, float r1, float r2) -> lg::Vec2 {
                const lg::Vec2 c1{s.x + (e.x - s.x) * 0.008f, s.y - r1};
                const lg::Vec2 c2{e.x - (e.x - s.x) * 0.016f, e.y - r2};
                const float a = (1.0f - u) * (1.0f - u) * (1.0f - u);
                const float b = 3.0f * u * (1.0f - u) * (1.0f - u);
                const float c = 3.0f * u * u * (1.0f - u);
                const float d = u * u * u;
                return {a * s.x + b * c1.x + c * c2.x + d * e.x,
                        a * s.y + b * c1.y + c * c2.y + d * e.y};
            };
            const float minY = 24.0f;
            for (int i = 0; i < 24; ++i) {
                float apex = s.y;
                for (int k = 0; k <= 20; ++k)
                    apex = std::min(apex, bezier(float(k) * 0.05f, rise1, rise2).y);
                if (apex >= minY) break;
                rise1 *= 0.9f;
                rise2 *= 0.9f;
            }
            const float u = static_cast<float>(cubicBezierEase(t, 0.425, 0.025, 0.575, 0.925));
            const lg::Vec2 pos = bezier(u, rise1, rise2);
            float sc = 1.0f;
            if (t <= 0.36f) sc = 1.0f;
            else if (t >= 0.80f) sc = 0.46f;
            else {
                const float k = (t - 0.36f) / 0.44f;
                sc = 1.0f - 0.54f * (k * k * (3.0f - 2.0f * k));
            }
            // Shrink cleanly into the toolbar button in the final 10%.
            const float opacity = t > 0.88f ? lg::clampf((1.0f - t) / 0.12f, 0.0f, 1.0f) : 1.0f;
            const float size = kCanvasPt * sc;
            style.opacity = opacity * (ctx.windowActive ? 1.0f : 0.9f);
            out.drawImage(img, {pos.x - size * 0.5f, pos.y - size * 0.5f, size, size}, style);
        }
    }

    static const lg::Image& compassImage() {
        static lg::Image cached = buildCompassImage();
        return cached;
    }

  private:
    struct Flight {
        lg::Vec2 origin{};
        lg::Vec2 target{};
        float elapsed = 0.0f;
    };
    std::vector<Flight> flights_;

    static double cubicBezierEase(double t, double x1, double y1, double x2, double y2) {
        auto bx = [&](double s) {
            return 3 * s * (1 - s) * (1 - s) * x1 + 3 * s * s * (1 - s) * x2 + s * s * s;
        };
        auto by = [&](double s) {
            return 3 * s * (1 - s) * (1 - s) * y1 + 3 * s * s * (1 - s) * y2 + s * s * s;
        };
        double lo = 0.0, hi = 1.0, s = t;
        for (int i = 0; i < 48; ++i) {
            const double x = bx(s);
            if (std::fabs(x - t) < 1e-7) break;
            if (x < t) lo = s; else hi = s;
            s = (lo + hi) * 0.5;
        }
        return by(s);
    }

    static float distToSegment(float px, float py, float ax, float ay, float bx, float by) {
        const float dx = bx - ax, dy = by - ay;
        const float lenSq = dx * dx + dy * dy;
        const float t = lenSq > 1e-6f ? lg::clampf(((px - ax) * dx + (py - ay) * dy) / lenSq, 0.0f, 1.0f) : 0.0f;
        return std::hypot(px - (ax + dx * t), py - (ay + dy * t));
    }

    static bool pointInTriangle(float px, float py, float ax, float ay, float bx, float by, float cx, float cy) {
        auto cross = [](float x1, float y1, float x2, float y2, float x3, float y3) {
            return (x1 - x3) * (y2 - y3) - (x2 - x3) * (y1 - y3);
        };
        const float d1 = cross(px, py, ax, ay, bx, by);
        const float d2 = cross(px, py, bx, by, cx, cy);
        const float d3 = cross(px, py, cx, cy, ax, ay);
        const bool hasNeg = (d1 < 0) || (d2 < 0) || (d3 < 0);
        const bool hasPos = (d1 > 0) || (d2 > 0) || (d3 > 0);
        return !(hasNeg && hasPos);
    }

    static lg::Image buildCompassImage() {
        constexpr int kSize = 192; // 96 pt @ 2x
        constexpr float kScale = float(kSize) / kCanvasPt;
        constexpr float kCx = kCanvasPt * 0.5f;
        constexpr float kCy = kCanvasPt * 0.5f;
        constexpr float kPi = 3.14159265358979323846f;
        const float ax = std::cos(kPi * 0.25f);
        const float ay = -std::sin(kPi * 0.25f); // NE in top-down coords
        const float pxv = -ay, pyv = ax;
        constexpr float kTip = 30.5f, kHalf = 4.9f;
        const float neX = kCx + ax * kTip, neY = kCy + ay * kTip;
        const float swX = kCx - ax * kTip, swY = kCy - ay * kTip;
        const float saX = kCx + pxv * kHalf, saY = kCy + pyv * kHalf;
        const float sbX = kCx - pxv * kHalf, sbY = kCy - pyv * kHalf;

        std::vector<uint8_t> rgba(size_t(kSize) * size_t(kSize) * 4u, 0);
        auto blend = [](float& dr, float& dg, float& db, float& da, float sr, float sg, float sb, float sa) {
            const float outA = sa + da * (1.0f - sa);
            if (outA <= 1e-6f) { dr = dg = db = da = 0.0f; return; }
            dr = (sr * sa + dr * da * (1.0f - sa)) / outA;
            dg = (sg * sa + dg * da * (1.0f - sa)) / outA;
            db = (sb * sa + db * da * (1.0f - sa)) / outA;
            da = outA;
        };

        // 2x2 supersampled coverage for razor-sharp edges matching CoreGraphics.
        constexpr int kSub = 2;
        for (int y = 0; y < kSize; ++y) {
            for (int x = 0; x < kSize; ++x) {
                float r = 0, g = 0, b = 0, a = 0;
                for (int sy = 0; sy < kSub; ++sy) {
                    for (int sx = 0; sx < kSub; ++sx) {
                        const float lx = (float(x) + (float(sx) + 0.5f) / float(kSub)) / kScale;
                        const float ly = (float(y) + (float(sy) + 0.5f) / float(kSub)) / kScale;
                        float pr = 0, pg = 0, pb = 0, pa = 0;

                        // Drop shadow under 41 pt white outer disc (offset y=+1, soft radius 6).
                        const float sd = std::hypot(lx - kCx, ly - (kCy + 1.0f)) - 41.0f;
                        if (sd < 6.5f) {
                            const float t = lg::clampf(1.0f - std::max(0.0f, sd + 1.5f) / 8.0f, 0.0f, 1.0f);
                            blend(pr, pg, pb, pa, 0, 0, 0, 0.30f * t * t);
                        }
                        // 41 pt white disc.
                        if (std::hypot(lx - kCx, ly - kCy) <= 41.0f) {
                            blend(pr, pg, pb, pa, 1, 1, 1, 1);
                        }
                        // 36.75 pt #9C9C9C dial face.
                        if (std::hypot(lx - kCx, ly - kCy) <= 36.75f) {
                            constexpr float kDial = 156.0f / 255.0f;
                            blend(pr, pg, pb, pa, kDial, kDial, kDial, 1);
                        }
                        // 48 white radial ticks (r = 27.25 .. 33.0, width = 1.3 pt, alpha = 0.78).
                        const float rd = std::hypot(lx - kCx, ly - kCy);
                        if (rd >= 26.2f && rd <= 34.0f) {
                            float ang = std::atan2(ly - kCy, lx - kCx);
                            if (ang < 0.0f) ang += 2.0f * kPi;
                            constexpr float step = kPi / 24.0f;
                            const float idx = std::round(ang / step) * step;
                            const float tdx = std::cos(idx), tdy = std::sin(idx);
                            if (distToSegment(lx, ly, kCx + tdx * 27.25f, kCy + tdy * 27.25f,
                                              kCx + tdx * 33.0f, kCy + tdy * 33.0f) <= 0.65f) {
                                blend(pr, pg, pb, pa, 1, 1, 1, 0.78f);
                            }
                        }
                        // NE filled half of compass needle.
                        if (pointInTriangle(lx, ly, saX, saY, neX, neY, sbX, sbY)) {
                            blend(pr, pg, pb, pa, 1, 1, 1, 1);
                        }
                        // SW stroked half of compass needle (1.0 pt white).
                        if (distToSegment(lx, ly, saX, saY, swX, swY) <= 0.5f ||
                            distToSegment(lx, ly, swX, swY, sbX, sbY) <= 0.5f) {
                            blend(pr, pg, pb, pa, 1, 1, 1, 1);
                        }
                        r += pr; g += pg; b += pb; a += pa;
                    }
                }
                constexpr float inv = 1.0f / float(kSub * kSub);
                const size_t idx = (size_t(y) * size_t(kSize) + size_t(x)) * 4u;
                rgba[idx + 0] = static_cast<uint8_t>(lg::clampf(r * inv * 255.0f + 0.5f, 0.0f, 255.0f));
                rgba[idx + 1] = static_cast<uint8_t>(lg::clampf(g * inv * 255.0f + 0.5f, 0.0f, 255.0f));
                rgba[idx + 2] = static_cast<uint8_t>(lg::clampf(b * inv * 255.0f + 0.5f, 0.0f, 255.0f));
                rgba[idx + 3] = static_cast<uint8_t>(lg::clampf(a * inv * 255.0f + 0.5f, 0.0f, 255.0f));
            }
        }
        return lg::Image::fromPixels(kSize, kSize, rgba, lg::PixelFormat::RGBA8);
    }
};

} // namespace safarium
