#pragma once

#include "image.hpp"
#include "renderer.hpp"
#include "web_engine.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace safarium {

// Pinch-to-zoom-proof, zero-CPU-readback (on macOS Metal) web backdrop backing
// for Safarium's Glass Mode toolbar. Supplies live scrolled-above-viewport and
// pinch-zoomed web rows behind [webR.x, 0 .. webR.y] cleanly with strict bounds
// invariants so scrolling, elastic overscroll, and pinch-to-zoom never crash or
// collapse the toolbar glass reflection.
class ToolbarGlassBacking {
public:
    struct FrameParams {
        uint64_t slotId = 0;
        uint64_t navRevision = 0;
        int zoomPercent = 100;
        lg::Rect webR{};
        float pixelScale = 2.0f;
        float shiftY = 0.0f;
        float overshootScale = 1.0f;
        bool underToolbar = false;
        bool pinching = false;
        PageViewport viewport{};
    };

    ToolbarGlassBacking();
    ~ToolbarGlassBacking();
    ToolbarGlassBacking(const ToolbarGlassBacking&) = delete;
    ToolbarGlassBacking& operator=(const ToolbarGlassBacking&) = delete;

    void reset();

    // Captures a GPU-native snapshot before Chromium applies pinch scale so rows
    // sliding above webR.y during pinch-to-zoom remain live, aligned, and sharp.
    void beginPinch(const lg::Image& liveFrame, const FrameParams& params);

    // Updates the GPU scroll history / pinch mapping and emits the backing strip
    // into DrawList (ImageLayer::Backdrop) behind [webR.x, 0 .. webR.y].
    void updateAndDraw(const lg::Image& liveFrame, const FrameParams& params, lg::DrawList& out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#if !defined(__APPLE__)
// Cross-platform CPU fallback for Windows / Linux builds (strict bounds-checked).
struct ToolbarGlassBacking::Impl {
    uint64_t slotId = 0;
    uint64_t navRevision = 0;
    int zoomPercent = 100;
    int texW = 0, texH = 0, stripH = 0;
    float lastVx = 0.f, lastVy = 0.f, lastScale = 1.f;
    uint64_t lastFrameRev = 0;
    int validRows = 0;
    std::vector<uint8_t> stripPixels;
    std::vector<uint8_t> prevFramePixels;
    lg::Image stripImage;

    bool snapValid = false;
    float snapOriginX = 0.f, snapOriginY = 0.f, snapScale = 1.f, snapPpc = 2.f;
    int snapW = 0, snapH = 0;
    lg::Image snapImage;

    // Establish the document and geometry before capturing the unzoomed
    // frame. The first paint may already have a different scale and origin.
    void prepare(const FrameParams& p, int w, int h) {
        const int rows = std::max(16, int(std::ceil((p.webR.y + 140.f) * std::max(1.f, p.pixelScale))));
        if (slotId == p.slotId && navRevision == p.navRevision && zoomPercent == p.zoomPercent &&
            texW == w && texH == h && stripH == rows) return;
        *this = Impl{};
        slotId = p.slotId;
        navRevision = p.navRevision;
        zoomPercent = p.zoomPercent;
        texW = w;
        texH = h;
        stripH = rows;
        lastVx = p.viewport.x;
        lastVy = p.viewport.y;
        lastScale = std::max(1.f, p.viewport.scale);
    }
};

inline ToolbarGlassBacking::ToolbarGlassBacking() : impl_(std::make_unique<Impl>()) {}
inline ToolbarGlassBacking::~ToolbarGlassBacking() = default;
inline void ToolbarGlassBacking::reset() { *impl_ = Impl{}; }

inline void ToolbarGlassBacking::beginPinch(const lg::Image& liveFrame, const FrameParams& params) {
    if (!liveFrame || liveFrame.width() <= 0 || liveFrame.height() <= 0) return;
    auto& s = *impl_;
    const int w = liveFrame.width(), h = liveFrame.height();
    const float ppc = params.viewport.height > 1.f ? float(h) / params.viewport.height : std::max(1.f, params.pixelScale);
    const float curScale = std::max(1.f, params.viewport.scale);
    s.prepare(params, w, h);
    if (s.snapValid && s.snapScale <= 1.005f && s.snapW == w) return;
    auto px = liveFrame.pixels();
    const size_t stride = size_t(w) * 4u;
    if (px.size() < stride * size_t(h)) return;
    const int above = (s.slotId == params.slotId && s.navRevision == params.navRevision &&
                       s.texW == w && s.stripH > 0 && s.validRows > 0 &&
                       s.stripPixels.size() >= stride * size_t(s.stripH))
        ? std::clamp(s.validRows, 0, s.stripH) : 0;
    std::vector<uint8_t> joined;
    joined.resize(stride * size_t(above + h));
    if (above > 0) {
        const size_t srcOff = size_t(s.stripH - above) * stride;
        std::memcpy(joined.data(), s.stripPixels.data() + srcOff, size_t(above) * stride);
    }
    std::memcpy(joined.data() + size_t(above) * stride, px.data(), size_t(h) * stride);
    s.snapImage = lg::Image::fromPixels(w, above + h, joined, lg::PixelFormat::PremultipliedRGBA8);
    s.snapValid = bool(s.snapImage);
    s.snapW = w;
    s.snapH = above + h;
    s.snapOriginX = params.viewport.x;
    s.snapOriginY = params.viewport.y - float(above) / std::max(0.01f, curScale * ppc);
    s.snapScale = curScale;
    s.snapPpc = ppc;
}

inline void ToolbarGlassBacking::updateAndDraw(const lg::Image& liveFrame, const FrameParams& params, lg::DrawList& out) {
    if (!liveFrame || !params.underToolbar || params.webR.y <= 1.f || params.overshootScale < 0.995f) return;
    auto& s = *impl_;
    const int w = liveFrame.width(), h = liveFrame.height();
    if (w <= 0 || h <= 0) return;
    const float dpr = std::max(1.f, params.pixelScale);
    const float ppc = params.viewport.height > 1.f ? float(h) / params.viewport.height : dpr;
    const float scale = std::max(1.f, params.viewport.scale);
    const size_t stride = size_t(w) * 4u;

    s.prepare(params, w, h);
    if (s.stripPixels.empty()) s.stripPixels.assign(stride * size_t(s.stripH), 0);

    if (scale > 1.005f && !s.snapValid) beginPinch(liveFrame, params);

    // Update scroll strip when scale is steady
    auto curPx = liveFrame.pixels();
    if (curPx.size() >= stride * size_t(h)) {
        if (std::fabs(scale - s.lastScale) > 0.01f || std::fabs(params.viewport.x - s.lastVx) > float(w) * 0.5f) {
            s.validRows = 0;
            s.lastScale = scale;
            s.lastVx = params.viewport.x;
            s.lastVy = params.viewport.y;
        } else {
            s.lastVx = params.viewport.x;
            const int dyPx = int(std::lround((params.viewport.y - s.lastVy) * scale * ppc));
            const uint64_t fixedMask = params.viewport.fixedTopMask;
            auto copyMaskedRows = [&](int dstRowStart, int srcRowStart, int rows) {
                for (int r = 0; r < rows; ++r) {
                    uint8_t* dst = s.stripPixels.data() + size_t(dstRowStart + r) * stride;
                    const uint8_t* src = s.prevFramePixels.data() + size_t(srcRowStart + r) * stride;
                    if (fixedMask == 0) {
                        std::memcpy(dst, src, stride);
                    } else if (fixedMask == ~0ULL) {
                        std::memset(dst, 0, stride);
                    } else {
                        for (int x = 0; x < w; ++x) {
                            const int col = std::clamp((x * 64) / std::max(1, w), 0, 63);
                            if ((fixedMask >> unsigned(col)) & 1ULL) {
                                dst[x * 4 + 0] = dst[x * 4 + 1] = dst[x * 4 + 2] = dst[x * 4 + 3] = 0;
                            } else {
                                std::memcpy(dst + x * 4, src + x * 4, 4);
                            }
                        }
                    }
                }
            };
            if (dyPx > 0 && s.prevFramePixels.size() >= stride * size_t(h)) {
                if (fixedMask == ~0ULL && s.validRows == 0) {
                    s.validRows = 0;
                } else if (dyPx < s.stripH) {
                    std::memmove(s.stripPixels.data(), s.stripPixels.data() + size_t(dyPx) * stride,
                                 size_t(s.stripH - dyPx) * stride);
                    const int copyRows = std::min(dyPx, h);
                    copyMaskedRows(s.stripH - copyRows, 0, copyRows);
                    s.validRows = std::min(s.stripH, s.validRows + copyRows);
                } else if (dyPx <= h) {
                    if (fixedMask == ~0ULL) {
                        s.validRows = 0;
                    } else {
                        const int srcY = dyPx - s.stripH;
                        copyMaskedRows(0, srcY, s.stripH);
                        s.validRows = s.stripH;
                    }
                } else {
                    s.validRows = 0;
                }
                s.lastVy = params.viewport.y;
                s.stripImage = lg::Image::fromPixels(w, s.stripH, s.stripPixels, lg::PixelFormat::PremultipliedRGBA8);
            } else if (dyPx < 0) {
                const int k = -dyPx;
                if (k < s.stripH && s.validRows > k) {
                    std::memmove(s.stripPixels.data() + size_t(k) * stride, s.stripPixels.data(),
                                 size_t(s.stripH - k) * stride);
                    std::memset(s.stripPixels.data(), 0, size_t(k) * stride);
                    s.validRows -= k;
                    s.stripImage = lg::Image::fromPixels(w, s.stripH, s.stripPixels, lg::PixelFormat::PremultipliedRGBA8);
                } else {
                    s.validRows = 0;
                }
                s.lastVy = params.viewport.y;
            }
        }
        const int maxFromTop = std::max(0, int(std::lround(params.viewport.y * scale * ppc)));
        s.validRows = std::min(s.validRows, maxFromTop);
        if (liveFrame.revision() != s.lastFrameRev || s.prevFramePixels.empty()) {
            s.prevFramePixels.assign(curPx.begin(), curPx.begin() + std::ptrdiff_t(stride * size_t(h)));
            s.lastFrameRev = liveFrame.revision();
        }
    }

    if (scale <= 1.002f && !params.pinching && s.snapValid) s.snapValid = false;

    const float seamY = params.webR.y + params.shiftY;
    if (seamY <= 0.5f) return;
    lg::ImageStyle st;
    st.layer = lg::ImageLayer::Backdrop;
    st.scale = lg::ImageScale::Stretch;
    st.opacity = 1.f;
    st.clipRect = {params.webR.x, 0.f, params.webR.w, std::min(seamY, params.webR.y)};

    if (scale > 1.005f && s.snapValid && s.snapImage) {
        const float cssW = (float(w) / ppc) / scale;
        const float cssBarH = (params.webR.y / std::max(1.f, params.webR.h)) * (float(h) / ppc) / scale;
        const float snapPxPerCss = s.snapPpc * s.snapScale;
        const float srcX0 = (params.viewport.x - s.snapOriginX) * snapPxPerCss;
        const float srcX1 = (params.viewport.x + cssW - s.snapOriginX) * snapPxPerCss;
        const float srcY0 = (params.viewport.y - cssBarH - s.snapOriginY) * snapPxPerCss;
        const float srcY1 = (params.viewport.y - s.snapOriginY) * snapPxPerCss;
        const float ix0 = std::clamp(srcX0, 0.f, float(s.snapW));
        const float ix1 = std::clamp(srcX1, 0.f, float(s.snapW));
        const float iy0 = std::clamp(std::max(srcY0, -s.snapOriginY * snapPxPerCss), 0.f, float(s.snapH));
        const float iy1 = std::clamp(srcY1, 0.f, float(s.snapH));
        if (ix1 - ix0 >= 2.f && iy1 - iy0 >= 2.f && srcX1 > srcX0 && srcY1 > srcY0) {
            const float tx0 = (ix0 - srcX0) / (srcX1 - srcX0);
            const float tx1 = (ix1 - srcX0) / (srcX1 - srcX0);
            const float ty0 = (iy0 - srcY0) / (srcY1 - srcY0);
            const float ty1 = (iy1 - srcY0) / (srcY1 - srcY0);
            st.source = {ix0, iy0, std::min(ix1 - ix0, float(s.snapW) - ix0), std::min(iy1 - iy0, float(s.snapH) - iy0)};
            out.drawImage(s.snapImage, {params.webR.x + tx0 * params.webR.w,
                                        params.shiftY + ty0 * params.webR.y,
                                        (tx1 - tx0) * params.webR.w,
                                        (ty1 - ty0) * params.webR.y}, st);
            return;
        }
    }

    const int needPx = std::clamp(int(std::ceil(params.webR.y * dpr)), 1, s.stripH);
    const int availPx = std::min(s.validRows, needPx);
    if (availPx >= 1 && s.stripImage) {
        const float visPt = float(availPx) / dpr;
        st.source = {0.f, float(s.stripH - availPx), float(w), float(availPx)};
        out.drawImage(s.stripImage, {params.webR.x, seamY - visPt, params.webR.w, visPt}, st);
    }
}
#endif

} // namespace safarium
