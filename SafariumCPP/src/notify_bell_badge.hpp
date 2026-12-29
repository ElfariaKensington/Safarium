#pragma once

#include "image.hpp"
#include "math_types.hpp"
#include "renderer.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace safarium {

// Exact 1:1 vector rasterization of Swift's `SafariNotifyBellShape` + `NotifyMeBellBadge`
// (top handle loop, curved dome + flared lip, bottom clapper arc, 4-stop diagonal gradient,
// 0.11 gradient interior fill, 2.25pt round-cap/join stroke). Cached per logical size.
inline const lg::Image& notifyBellGlyphImage(float badgeSizePt) {
    struct CachedGlyph {
        int key = 0;
        lg::Image image;
    };
    static std::vector<CachedGlyph> cache;
    const int key = int(std::lround(badgeSizePt * 10.f));
    for (const auto& entry : cache) {
        if (entry.key == key && entry.image) return entry.image;
    }

    constexpr float kPi = 3.14159265358979323846f;
    const float scale = badgeSizePt / 64.f;
    const float glyphPt = 38.f * scale;
    // Pad by 4pt scaled so the 2.25pt stroke never clips at texture bounds.
    const float padNorm = 0.08f;
    const int px = std::clamp(int(std::ceil(glyphPt * (1.f + 2.f * padNorm) * 2.f)), 32, 160);

    struct Pt { float x, y; };
    auto sampleCubic = [](Pt p0, Pt c1, Pt c2, Pt p3, int steps, std::vector<Pt>& out) {
        for (int i = 1; i <= steps; ++i) {
            const float t = float(i) / float(steps);
            const float u = 1.f - t;
            const float x = u*u*u*p0.x + 3*u*u*t*c1.x + 3*u*t*t*c2.x + t*t*t*p3.x;
            const float y = u*u*u*p0.y + 3*u*u*t*c1.y + 3*u*t*t*c2.y + t*t*t*p3.y;
            out.push_back({x, y});
        }
    };
    auto sampleQuad = [](Pt p0, Pt c, Pt p2, int steps, std::vector<Pt>& out) {
        for (int i = 1; i <= steps; ++i) {
            const float t = float(i) / float(steps);
            const float u = 1.f - t;
            out.push_back({u*u*p0.x + 2*u*t*c.x + t*t*p2.x,
                           u*u*p0.y + 2*u*t*c.y + t*t*p2.y});
        }
    };

    // 1. Top handle loop (185 deg -> 355 deg over top in y-down space)
    std::vector<Pt> loopPts;
    for (int i = 0; i <= 24; ++i) {
        const float deg = 185.f + (170.f * float(i) / 24.f);
        const float rad = deg * kPi / 180.f;
        loopPts.push_back({0.5f + 0.115f * std::cos(rad), 0.155f + 0.115f * std::sin(rad)});
    }

    // 2. Closed bell dome & flared lip
    const float bodyTopY = 0.21f, lipY = 0.74f;
    const float leftLipX = 0.145f, rightLipX = 0.855f, neckHalfW = 0.275f;
    std::vector<Pt> bodyPts;
    const Pt crownL{0.5f - neckHalfW, bodyTopY + 0.16f};
    const Pt crownR{0.5f + neckHalfW, bodyTopY + 0.16f};
    const Pt rightFlareEnd{rightLipX, lipY - 0.045f};
    const Pt rightLipEnd{rightLipX - 0.055f, lipY + 0.02f};
    const Pt leftLipStart{leftLipX + 0.055f, lipY + 0.02f};
    const Pt leftFlareStart{leftLipX, lipY - 0.045f};
    bodyPts.push_back(crownL);
    sampleCubic(crownL, {0.5f - neckHalfW, bodyTopY - 0.02f}, {0.5f + neckHalfW, bodyTopY - 0.02f}, crownR, 24, bodyPts);
    sampleCubic(crownR, {0.5f + neckHalfW, 0.54f}, {rightLipX - 0.02f, 0.63f}, rightFlareEnd, 20, bodyPts);
    sampleQuad(rightFlareEnd, {rightLipX + 0.015f, lipY + 0.02f}, rightLipEnd, 10, bodyPts);
    bodyPts.push_back(leftLipStart);
    sampleQuad(leftLipStart, {leftLipX - 0.015f, lipY + 0.02f}, leftFlareStart, 10, bodyPts);
    sampleCubic(leftFlareStart, {leftLipX + 0.02f, 0.63f}, {0.5f - neckHalfW, 0.54f}, crownL, 20, bodyPts);

    // 3. Bottom clapper arc (12 deg -> 168 deg below lip in y-down space)
    std::vector<Pt> clapperPts;
    for (int i = 0; i <= 24; ++i) {
        const float deg = 12.f + (156.f * float(i) / 24.f);
        const float rad = deg * kPi / 180.f;
        clapperPts.push_back({0.5f + 0.135f * std::cos(rad), lipY + 0.025f + 0.135f * std::sin(rad)});
    }

    auto segDistSq = [](Pt p, Pt a, Pt b) {
        const float abx = b.x - a.x, aby = b.y - a.y;
        const float len2 = abx * abx + aby * aby;
        float t = len2 > 1e-12f ? ((p.x - a.x) * abx + (p.y - a.y) * aby) / len2 : 0.f;
        t = std::clamp(t, 0.f, 1.f);
        const float dx = p.x - (a.x + abx * t), dy = p.y - (a.y + aby * t);
        return dx * dx + dy * dy;
    };
    auto minPolyDist = [&](Pt p, const std::vector<Pt>& poly) {
        float best = 1e9f;
        for (size_t i = 1; i < poly.size(); ++i)
            best = std::min(best, segDistSq(p, poly[i - 1], poly[i]));
        return std::sqrt(best);
    };
    auto insideBody = [&](Pt p) {
        bool inside = false;
        for (size_t i = 0, j = bodyPts.size() - 1; i < bodyPts.size(); j = i++) {
            const Pt a = bodyPts[i], b = bodyPts[j];
            if (((a.y > p.y) != (b.y > p.y)) &&
                (p.x < (b.x - a.x) * (p.y - a.y) / ((b.y - a.y) + 1e-12f) + a.x))
                inside = !inside;
        }
        return inside;
    };
    auto bellGradient = [](float u, float v) -> lg::Vec4 {
        const float t = std::clamp((u + v) * 0.5f, 0.f, 1.f);
        constexpr float pos[4] = {0.00f, 0.36f, 0.68f, 1.00f};
        const lg::Vec4 cols[4] = {
            lg::Vec4::rgba(0.14f, 0.16f, 0.21f, 1.f),
            lg::Vec4::rgba(0.26f, 0.43f, 0.65f, 1.f),
            lg::Vec4::rgba(0.70f, 0.42f, 0.44f, 1.f),
            lg::Vec4::rgba(0.55f, 0.71f, 0.53f, 1.f),
        };
        for (int i = 0; i < 3; ++i) {
            if (t <= pos[i + 1]) {
                const float f = (t - pos[i]) / (pos[i + 1] - pos[i]);
                return lg::lerp4(cols[i], cols[i + 1], f);
            }
        }
        return cols[3];
    };

    const float halfStroke = (2.25f / 38.f) * 0.5f;
    const float span = 1.f + 2.f * padNorm;
    const float aa = span / float(px);
    std::vector<uint8_t> rgba(size_t(px) * size_t(px) * 4u, 0);

    for (int y = 0; y < px; ++y) {
        for (int x = 0; x < px; ++x) {
            float sr = 0.f, sg = 0.f, sb = 0.f, sa = 0.f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    const float u = ((float(x) + 0.25f + 0.5f * float(sx)) / float(px)) * span - padNorm;
                    const float v = ((float(y) + 0.25f + 0.5f * float(sy)) / float(px)) * span - padNorm;
                    const Pt p{u, v};
                    const float d = std::min({minPolyDist(p, loopPts), minPolyDist(p, bodyPts), minPolyDist(p, clapperPts)});
                    const float strokeCov = std::clamp((halfStroke + aa * 0.5f - d) / aa, 0.f, 1.f);
                    const float fillCov = insideBody(p) ? 0.11f : 0.f;
                    const float alpha = strokeCov + fillCov * (1.f - strokeCov);
                    if (alpha > 1e-4f) {
                        const lg::Vec4 col = bellGradient(u, v);
                        sr += col.x * alpha;
                        sg += col.y * alpha;
                        sb += col.z * alpha;
                        sa += alpha;
                    }
                }
            }
            const size_t idx = (size_t(y) * size_t(px) + size_t(x)) * 4u;
            rgba[idx + 0] = uint8_t(std::clamp(sr * 0.25f * 255.f + 0.5f, 0.f, 255.f));
            rgba[idx + 1] = uint8_t(std::clamp(sg * 0.25f * 255.f + 0.5f, 0.f, 255.f));
            rgba[idx + 2] = uint8_t(std::clamp(sb * 0.25f * 255.f + 0.5f, 0.f, 255.f));
            rgba[idx + 3] = uint8_t(std::clamp(sa * 0.25f * 255.f + 0.5f, 0.f, 255.f));
        }
    }

    cache.push_back({key, lg::Image::fromPixels(px, px, rgba, lg::PixelFormat::PremultipliedRGBA8)});
    return cache.back().image;
}

inline void drawNotifyMeBellBadge(const lg::ElementContext& ctx, lg::DrawList& dl, lg::Rect badge,
                                  lg::Vec4 clipRect, bool overlay, float opacity = 1.f) {
    const float scale = badge.w / 64.f;
    auto& rects = overlay ? dl.uiOverlayRects : dl.uiMainRects;
    rects.push_back(lg::makeRectCmd(ctx, badge, badge.w * 0.25f,
                                    lg::Vec4::rgba(0.f, 0.f, 0.f, 0.02f * opacity),
                                    lg::Vec4::rgba(0.f, 0.f, 0.f, 0.075f * opacity),
                                    0.85f * scale, {}, 0.f, 0.f, clipRect));
    const lg::Image& glyph = notifyBellGlyphImage(badge.w);
    const float glyphDraw = 38.f * scale * 1.16f;
    const lg::Rect dst{badge.center().x - glyphDraw * 0.5f, badge.center().y - glyphDraw * 0.5f,
                       glyphDraw, glyphDraw};
    lg::ImageStyle st;
    st.opacity = opacity;
    st.layer = overlay ? lg::ImageLayer::Overlay : lg::ImageLayer::Main;
    st.scale = lg::ImageScale::Stretch;
    st.clipRect = clipRect;
    dl.drawImage(glyph, dst, st);
}

} // namespace safarium
